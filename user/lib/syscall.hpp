#pragma once
#include <oz/SyscallNumbers.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/IPCProtocol.hpp>
#include <oz/SchedTypes.hpp>
#include "cspace_allocator.hpp"
#include <cstdint>
#include <cstddef>

namespace oz {

struct PtCacheEntry {
    std::uint32_t vspace_cap{0};
    std::uint32_t pt_cap{0};
    std::uint8_t  level{0}; // 1: PT, 2: PD, 3: PDPT
    bool          valid{false};
    std::uint64_t va_prefix{0};
};
static constexpr std::size_t PT_CACHE_SIZE = 1024;

struct alignas(8) IpcRegs {
    std::uint64_t rax;
    std::uint64_t rdi;
    std::uint64_t rsi;
    std::uint64_t rdx;
    std::uint64_t r10;
    std::uint64_t r8;
    std::uint64_t r9;
    std::uint64_t r12;
    std::uint64_t r13;
};
static_assert(sizeof(IpcRegs) == 72, "IpcRegs must be packed 9 words (72 bytes)");

// Single unified 9-register syscall instruction primitive in userspace
inline void sys_raw_ipc(IpcRegs* regs) {
    register std::uint64_t r_rax __asm__("rax") = regs->rax;
    register std::uint64_t r_rdi __asm__("rdi") = regs->rdi;
    register std::uint64_t r_rsi __asm__("rsi") = regs->rsi;
    register std::uint64_t r_rdx __asm__("rdx") = regs->rdx;
    register std::uint64_t r_r10 __asm__("r10") = regs->r10;
    register std::uint64_t r_r8  __asm__("r8")  = regs->r8;
    register std::uint64_t r_r9  __asm__("r9")  = regs->r9;
    register std::uint64_t r_r12 __asm__("r12") = regs->r12;
    register std::uint64_t r_r13 __asm__("r13") = regs->r13;

    __asm__ volatile (
        "syscall"
        : "+a"(r_rax), "+D"(r_rdi), "+S"(r_rsi), "+d"(r_rdx),
          "+r"(r_r10), "+r"(r_r8), "+r"(r_r9), "+r"(r_r12), "+r"(r_r13)
        :
        : "rcx", "r11", "memory"
    );

    regs->rax = r_rax;
    regs->rdi = r_rdi;
    regs->rsi = r_rsi;
    regs->rdx = r_rdx;
    regs->r10 = r_r10;
    regs->r8  = r_r8;
    regs->r9  = r_r9;
    regs->r12 = r_r12;
    regs->r13 = r_r13;
}

struct SysInvokeResult {
    std::int64_t  code{0};        // システムコール成否 (0=成功 / 負数=エラー)
    bool          has_cap{false}; // Capability 受信フラグ (rax の bit 16)
    std::uint64_t badge{0};       // 受信バッジ (Recv/ReplyRecv 時の rdi)
    std::uint64_t rsi{0};         // payload[0] (操作ステータス / 戻り値データ0)
    std::uint64_t rdx{0};         // payload[1] (戻り値データ1)
    std::uint64_t r10{0};         // payload[2] (戻り値データ2)
    std::uint64_t r8{0};          // payload[3] (戻り値データ3)
    std::uint64_t r9{0};          // payload[4] (戻り値データ4)
    std::uint64_t r12{0};         // payload[5] (戻り値データ5 / Capモード時は0)

    bool is_ok() const { return code >= 0; }
};

SysInvokeResult sys_invoke_ipc(std::uint64_t ctrl_rax, std::uint64_t ep_cptr,
                               std::uint64_t data0 = 0, std::uint64_t data1 = 0,
                               std::uint64_t data2 = 0, std::uint64_t data3 = 0,
                               std::uint64_t data4 = 0, std::uint64_t data5_or_send_cptr = 0,
                               std::uint64_t recv_cptr = 0);

inline constexpr std::uint32_t IPC_FLAG_CAP_COPY_DELETE = (1U << 4);

std::uint32_t sys_ensure_intermediate_pt_cptr(std::uint32_t vspace_cap, std::uint64_t ram_cptr, std::uint64_t virt_addr, std::uint32_t target_level);
int sys_vspace_map_with_pagetables_cptr(std::uint32_t vspace_cap, std::uint64_t ram_cptr, std::uint64_t cap_cptr,
                                        std::uint64_t virt_addr, std::uint64_t flags, std::uint64_t size = 4096);

extern "C" {

extern PtCacheEntry g_pt_cache[PT_CACHE_SIZE];

[[deprecated("Use sys_invoke or sys_invoke_ipc for pure IPC ABI")]]
std::uint64_t syscall(std::uint64_t number, std::uint64_t arg1, std::uint64_t arg2, std::uint64_t arg3, std::uint64_t arg4, std::uint64_t arg5, std::uint64_t arg6);
std::int64_t sys_invoke(std::uint64_t receiver_cptr, std::uint64_t op_and_flags,
                        std::uint64_t arg1 = 0, std::uint64_t arg2 = 0,
                        std::uint64_t arg3 = 0, std::uint64_t arg4 = 0,
                        std::uint64_t arg5 = 0);
void sys_exit(int status);
void sys_park(std::uint32_t tcb_cap = CAP_SELF_TCB);
std::size_t sys_write(const char* str);

// RAM memory management
int sys_ram_retype(std::uint32_t ram_cap, ObjectType target_type, std::uint64_t arg, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits = 12);
int sys_ram_slice(std::uint32_t ram_cap, std::uint64_t page_count, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits = 12);
int sys_ram_reset(std::uint32_t ram_cap);
int sys_ram_get_info(std::uint32_t ram_cap, std::uint64_t* out_total_bytes, std::uint64_t* out_remaining_bytes, std::uint64_t* out_remaining_pages = nullptr);
int sys_frame_derive_subframe(std::uint32_t frame_cap, std::uint64_t offset_pages, std::uint64_t count_pages, std::uint32_t req_rights, std::uint32_t target_cspace, std::uint32_t target_slot);

// Endpoint management
int sys_endpoint_create(std::uint32_t ram_cap,
                        std::uint32_t target_cs0, std::uint32_t slot0,
                        std::uint32_t target_cs1, std::uint32_t slot1,
                        ChannelMode mode0 = ChannelMode::BLOCKING,
                        ChannelMode mode1 = ChannelMode::BLOCKING);

// 9-Register Pure IPC ABI wrappers with recv_slot
bool sys_call(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t recv_slot = 0);
bool sys_call_recv_cap(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t* out_slot = nullptr);
int sys_call_ext(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t flags = 0, std::uint32_t recv_slot = 0);
int sys_reply_and_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t flags = 0, std::uint32_t recv_slot = 0);
int sys_reply_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t recv_slot = 0);

// Capability-based memory management
int sys_pagetable_map(std::uint32_t parent_pt_cap, std::uint32_t index, std::uint32_t child_pt_cap);
int sys_pagetable_map_frame(std::uint32_t pt_cap, std::uint32_t index, std::uint64_t frame_cap, std::uint64_t flags, std::uint64_t page_offset = 0);
int sys_pt_unmap(std::uint32_t pt_cap, std::uint64_t index);
int sys_cap_identify(std::uint32_t cap_id, CapInfo* info);

// Helper functions for hierarchical page table management
std::uint32_t sys_pagetable_alloc(std::uint32_t ram_cap, std::uint32_t level);
std::uint32_t sys_io_pagetable_alloc(std::uint32_t ram_cap, std::uint32_t level = 0);
int sys_iopt_map_table(std::uint32_t parent_iopt_cap, std::uint64_t index, std::uint32_t child_iopt_cap);
int sys_iopt_map_frame(std::uint32_t iopt_cap, std::uint64_t index, std::uint64_t frame_cap,
                       std::uint64_t io_flags, std::uint64_t page_offset = 0);
int sys_iopt_unmap(std::uint32_t iopt_cap, std::uint64_t index);
std::uint32_t sys_alloc_shared_pt(std::uint32_t ram_cap, std::size_t num_pages, std::uint64_t flags);
std::uint32_t sys_ensure_intermediate_pt(std::uint32_t vspace_cap, std::uint32_t ram_cap, std::uint64_t virt_addr, std::uint32_t target_level);

int sys_vspace_map(std::uint32_t vspace_cap, std::uint32_t frame_cap,
                   std::uint64_t virt_addr, std::uint64_t flags);
int sys_vspace_ensure_pagetables_range(std::uint32_t vspace_cap, std::uint32_t ram_cap,
                                       std::uint64_t start_vaddr, std::uint64_t size);
int sys_vspace_map_with_pagetables(std::uint32_t vspace_cap, std::uint32_t ram_cap,
                                   std::uint32_t frame_cap, std::uint64_t virt_addr,
                                   std::uint64_t flags, std::uint64_t size = 4096);
int sys_vspace_unmap(std::uint32_t vspace_cap, std::uint64_t virt_addr);
int sys_vspace_unmap_range(std::uint32_t vspace_cap, std::uint64_t start_virt_addr, std::uint64_t size);
std::uint64_t sys_frame_phys_addr(std::uint32_t frame_cap);
std::uint64_t sys_frame_size(std::uint32_t frame_cap);

void sys_debug_print(const char* str);
int sys_debug_write(const char* buf, std::size_t len);

// Capability management
int sys_cap_mint(std::uint32_t target_cspace, std::uint32_t target_slot, std::uint32_t src_cap, std::uint32_t new_rights, std::uint64_t badge = 0, std::uint8_t child_size_bits = 12, std::uint64_t badge_hi = 0);
int sys_cap_revoke(std::uint32_t cap_id);
int sys_cap_delete(std::uint32_t cap_id);
int sys_cap_copy(std::uint32_t dest_slot, std::uint32_t src_slot, std::uint32_t rights);
int sys_cnode_derive(std::uint32_t cnode, std::uint32_t src_cap, std::uint32_t dest_slot, std::uint32_t rights);
int sys_cap_derive(std::uint32_t receiver, std::uint32_t parent_cap, std::uint32_t dest_slot, std::uint32_t rights, std::uint64_t badge = 0, std::uint64_t badge_hi = 0);

// Process/thread management
int sys_tcb_set_cspace(std::uint32_t tcb_cap, std::uint32_t cspace_cap, std::uint32_t rights_mask = 0);
int sys_tcb_set_vspace(std::uint32_t tcb_cap, std::uint32_t vspace_cap);
int sys_tcb_set_context(std::uint32_t tcb_cap, std::uint64_t rip, std::uint64_t user_rsp);
int sys_tcb_configure(std::uint32_t tcb_cap, std::uint32_t cspace_cap,
                      std::uint32_t vspace_cap, std::uint64_t rip,
                      std::uint64_t user_rsp);
int sys_tcb_set_fault_endpoint(std::uint32_t tcb_cap, std::uint32_t ep_cap, std::uint32_t exception_mask = 0);
int sys_tcb_set_fault_notification(std::uint32_t tcb_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi = 0);
int sys_tcb_resume_fault(std::uint32_t tcb_cap);
int sys_tcb_get_fault_info(std::uint32_t tcb_cap, TcbFaultInfo* out_info);
int sys_tcb_cancel_ipc(std::uint32_t tcb_cap);
int sys_tcb_get_cpu_time(std::uint32_t tcb_cap, std::uint64_t* out_cycles);
int sys_tcb_get_id(std::uint32_t tcb_cap, std::uint64_t* out_id);
int sys_tcb_bind_sched_node(std::uint32_t tcb_cap, std::uint32_t sched_cap);
inline int sys_tcb_unbind_sched_node(std::uint32_t tcb_cap) {
    return sys_tcb_bind_sched_node(tcb_cap, 0);
}
int sys_sched_node_bind_notification(std::uint32_t sched_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi = 0);
int sys_sched_node_get_state(std::uint32_t sched_cap, SchedNodeStateInfo* out_info, bool peek = false);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type-c-linkage"
SchedResult sys_sched_node_switch(std::uint32_t target_sched_cap, std::uint64_t time_limit_us = 0);
#pragma GCC diagnostic pop
[[noreturn]] inline void sys_sched_node_exit(int exit_code) {
    sys_exit(exit_code);
    while (true) {}
}
int sys_irq_configure_budget(std::uint32_t irq_handler_cap, std::uint64_t budget_us, std::uint32_t dest_slot = 0);
int sys_irq_trigger(std::uint32_t irq_handler_cap);
int sys_irq_get(std::uint32_t irq_cnode_cap, std::uint8_t vector, std::uint32_t target_cspace, std::uint32_t target_slot);
int sys_irq_set_notification(std::uint32_t irq_handler_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi = 0);

int sys_cspace_cap_insert(std::uint32_t cspace_cap, std::uint32_t target_slot,
                          std::uint32_t src_cap, std::uint32_t rights, std::uint8_t child_size_bits = 12);
std::uint32_t sys_vspace_create(std::uint32_t ram_cap);

// Hardware resource management
int sys_ioport_create(std::uint32_t parent_ioport_cap, std::uint16_t base_port, std::uint32_t port_count, std::uint32_t target_cspace, std::uint32_t target_slot);
std::uint64_t sys_ioport_read(std::uint32_t ioport_cap, std::uint16_t port, std::uint32_t width);
int sys_ioport_write(std::uint32_t ioport_cap, std::uint16_t port, std::uint64_t value, std::uint32_t width);

// Device & IOMMU management
int sys_device_control_get_group_count(std::uint32_t dev_ctrl_cap, std::uint32_t* out_count,
                                       std::uint8_t* out_pt_levels = nullptr, bool* out_iommu_enabled = nullptr);
int sys_device_control_get_group_device_count(std::uint32_t dev_ctrl_cap, std::uint32_t group_id, std::uint32_t* out_count);
int sys_device_control_get_group_device_info(std::uint32_t dev_ctrl_cap, std::uint32_t group_id, std::uint32_t index,
                                             std::uint32_t* out_segment_bdf, std::uint32_t* out_vendor_device_id,
                                             std::uint32_t* out_class_code);
int sys_device_control_create_group(std::uint32_t dev_ctrl_cap, std::uint32_t group_id,
                                    std::uint32_t target_cspace, std::uint32_t target_slot);
int sys_iommu_group_bind_ioas(std::uint32_t group_cap, std::uint32_t root_iopt_cap);
int sys_iommu_group_unbind_ioas(std::uint32_t group_cap);
int sys_iommu_group_create_device(std::uint32_t group_cap, std::uint32_t segment_bdf,
                                  std::uint32_t target_cspace, std::uint32_t target_slot);
int sys_iommu_group_set_fault_notification(std::uint32_t group_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi = 0);
int sys_iommu_group_get_last_fault(std::uint32_t group_cap, std::uint64_t* out_addr, std::uint64_t* out_info);
int sys_device_set_bus_master(std::uint32_t device_cap, bool enable);
int sys_device_derive_bar_frame(std::uint32_t device_cap, std::uint32_t bar_idx,
                                std::uint32_t target_cspace, std::uint32_t target_slot);
int sys_device_read_config(std::uint32_t device_cap, std::uint16_t offset, std::uint8_t width, std::uint32_t* out_val);
int sys_device_write_config(std::uint32_t device_cap, std::uint16_t offset, std::uint8_t width, std::uint32_t val);
int sys_device_reset(std::uint32_t device_cap, std::uint64_t phase = 0);
int sys_device_configure_msi(std::uint32_t device_cap, std::uint32_t msi_index, std::uint32_t irq_handler_cap);

// Notification management (RecvNotification / SendNotification, 128-bit mask)
int sys_notification_signal(std::uint32_t send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi = 0);
int sys_notification_wait(std::uint32_t recv_notif_cap, std::uint64_t* out_lo, std::uint64_t* out_hi = nullptr);
int sys_endpoint_bind_notification(std::uint32_t ep_cap, std::uint32_t send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi = 0);
int sys_notification_poll(std::uint32_t recv_notif_cap, std::uint64_t* out_lo, std::uint64_t* out_hi = nullptr);
int sys_notification_bind_parent(std::uint32_t child_recv_notif_cap, std::uint32_t parent_send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi = 0);
int sys_notification_unbind_parent(std::uint32_t child_recv_notif_cap);
int sys_notification_create_sender_in(std::uint32_t recv_notif_cap, std::uint32_t target_cspace, std::uint32_t target_slot,
                                    std::uint32_t requested_rights, std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0,
                                    std::uint8_t child_size_bits = 12);

} // extern "C"

[[deprecated("Use sys_invoke or sys_invoke_ipc for pure IPC ABI")]]
inline std::uint64_t syscall(Syscall number,
                             std::uint64_t arg1 = 0, std::uint64_t arg2 = 0,
                             std::uint64_t arg3 = 0, std::uint64_t arg4 = 0,
                             std::uint64_t arg5 = 0, std::uint64_t arg6 = 0) {
    return syscall(static_cast<std::uint64_t>(number), arg1, arg2, arg3, arg4, arg5, arg6);
}

// Backward-compatible and convenience userland wrappers (inlined to avoid C linkage collision)
inline int sys_reply(const IPCMessage* reply_msg) {
    return sys_reply_and_recv(0, reply_msg, nullptr, 0);
}

inline int sys_recv(std::uint32_t ep_cap, IPCMessage* recv_msg, std::uint32_t flags = 0, std::uint32_t recv_slot = 0) {
    return sys_reply_and_recv(ep_cap, nullptr, recv_msg, flags, recv_slot);
}

inline std::uint32_t sys_ram_retype(std::uint32_t ram_cap, ObjectType target_type, std::uint64_t arg) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;
    int res = sys_ram_retype(ram_cap, target_type, arg, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline std::uint32_t sys_ram_slice(std::uint32_t ram_cap, std::uint64_t page_count) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;
    int res = sys_ram_slice(ram_cap, page_count, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline std::uint32_t sys_frame_derive_subframe(std::uint32_t frame_cap, std::uint64_t offset_pages,
                                             std::uint64_t count_pages,
                                             std::uint32_t req_rights = static_cast<std::uint32_t>(CapRights::ALL)) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;
    int res = sys_frame_derive_subframe(frame_cap, offset_pages, count_pages, req_rights, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline bool sys_endpoint_create(std::uint32_t ram_cap, std::uint32_t* out_cap0, std::uint32_t* out_cap1,
                                ChannelMode mode0 = ChannelMode::BLOCKING, ChannelMode mode1 = ChannelMode::BLOCKING) {
    if (!out_cap0 || !out_cap1) return false;

    std::uint32_t s0 = g_slot_allocator.allocate_one();
    std::uint32_t s1 = g_slot_allocator.allocate_one();
    if (s0 == INVALID_CAP_ID || s1 == INVALID_CAP_ID) {
        if (s0 != INVALID_CAP_ID) g_slot_allocator.free(s0);
        if (s1 != INVALID_CAP_ID) g_slot_allocator.free(s1);
        return false;
    }

    int res = sys_endpoint_create(ram_cap, CAP_SELF_CSPACE, s0, CAP_SELF_CSPACE, s1, mode0, mode1);
    if (res != 0) {
        g_slot_allocator.free(s0);
        g_slot_allocator.free(s1);
        return false;
    }

    *out_cap0 = s0;
    *out_cap1 = s1;
    return true;
}

inline std::uint32_t sys_frame_alloc(std::uint32_t ram_cap, std::uint64_t num_pages) {
    if (num_pages == 0) return INVALID_CAP_ID;
    return sys_ram_retype(ram_cap, ObjectType::Frame, num_pages);
}

inline std::uint32_t sys_cap_mint(std::uint32_t src_cap, std::uint32_t new_rights, std::uint64_t badge = 0, std::uint64_t badge_hi = 0) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_cap_mint(CAP_SELF_CSPACE, slot, src_cap, new_rights, badge, 12, badge_hi);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline int sys_cnode_derive(std::uint32_t src_cap, std::uint32_t dest_slot, std::uint32_t rights) {
    return sys_cnode_derive(CAP_SELF_CSPACE, src_cap, dest_slot, rights);
}

// Retype / create a RecvEndpoint directly via RamOp::Retype
inline std::uint32_t sys_retype_recv_endpoint(std::uint32_t ram_cap) {
    return sys_ram_retype(ram_cap, ObjectType::RecvEndpoint, 0);
}
inline int sys_retype_recv_endpoint(std::uint32_t ram_cap, std::uint32_t target_cspace, std::uint32_t target_slot) {
    return sys_ram_retype(ram_cap, ObjectType::RecvEndpoint, 0, target_cspace, target_slot);
}

// CreateSendEndpoint: create root send endpoint from recv_ep (r13 = dest_cptr)
inline int sys_recv_endpoint_create_sender(std::uint64_t recv_ep_cptr, std::uint64_t dest_cptr, CapRights requested_rights = CapRights::ALL, std::uint64_t badge = 0, std::uint64_t mode = 0) {
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              to_root_cptr(recv_ep_cptr),
                              static_cast<std::uint64_t>(RecvEndpointOp::CreateSendEndpoint),
                              requested_rights.raw(),
                              badge,
                              mode,
                              0,
                              0,
                              to_root_cptr(dest_cptr));
    return res.code != 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

// DeriveSendEndpoint: derive sub-sender from existing send_ep using recv_ep authority (r12 = parent_send_ep_cptr, r13 = dest_cptr)
inline int sys_recv_endpoint_derive_sender(std::uint64_t recv_ep_cptr, std::uint64_t parent_send_ep_cptr, std::uint64_t dest_cptr, CapRights requested_rights = CapRights::ALL, std::uint64_t badge = 0) {
    if (parent_send_ep_cptr == CPTR_NULL || dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY_REVOKE),
                              to_root_cptr(recv_ep_cptr),
                              static_cast<std::uint64_t>(RecvEndpointOp::DeriveSendEndpoint),
                              requested_rights.raw(),
                              badge,
                              0,
                              0,
                              to_root_cptr(parent_send_ep_cptr),
                              to_root_cptr(dest_cptr));
    return res.code != 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

// UnbindNotification from RecvEndpoint
inline int sys_recv_endpoint_unbind_notification(std::uint64_t recv_ep_cptr) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              to_root_cptr(recv_ep_cptr),
                              static_cast<std::uint64_t>(RecvEndpointOp::UnbindNotification));
    return res.code != 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

// BindNotification to RecvEndpoint (r12 = send_notif_cptr, rdx = mask_lo, r10 = mask_hi)
inline int sys_recv_endpoint_bind_notification(std::uint64_t recv_ep_cptr, std::uint64_t send_notif_cptr,
                                               std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) {
    if (send_notif_cptr == CPTR_NULL || send_notif_cptr == INVALID_CAP_ID) {
        return sys_recv_endpoint_unbind_notification(recv_ep_cptr);
    }
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              to_root_cptr(recv_ep_cptr),
                              static_cast<std::uint64_t>(RecvEndpointOp::BindNotification),
                              mask_lo,
                              mask_hi,
                              0,
                              0,
                              to_root_cptr(send_notif_cptr),
                              0);
    return res.code != 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

// CreateSendNotification: create root SendNotification from RecvNotification (r13 = dest_cptr)
inline int sys_recv_notification_create_sender(std::uint64_t recv_notif_cptr, std::uint64_t dest_cptr,
                                               CapRights requested_rights = CapRights::ALL,
                                               std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) {
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              to_root_cptr(recv_notif_cptr),
                              static_cast<std::uint64_t>(RecvNotificationOp::CreateSendNotification),
                              requested_rights.raw(),
                              mask_lo,
                              mask_hi,
                              0,
                              0,
                              to_root_cptr(dest_cptr));
    return res.code != 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

// DeriveSendNotification: derive child SendNotification from existing SendNotification using RecvNotification authority
inline int sys_recv_notification_derive_sender(std::uint64_t recv_notif_cptr, std::uint64_t parent_send_cptr,
                                               std::uint64_t dest_cptr, CapRights requested_rights = CapRights::ALL,
                                               std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) {
    if (parent_send_cptr == CPTR_NULL || dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY_REVOKE),
                              to_root_cptr(recv_notif_cptr),
                              static_cast<std::uint64_t>(RecvNotificationOp::DeriveSendNotification),
                              requested_rights.raw(),
                              mask_lo,
                              mask_hi,
                              0,
                              to_root_cptr(parent_send_cptr),
                              to_root_cptr(dest_cptr));
    return res.code != 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

inline int sys_cap_derive(std::uint32_t cap, std::uint32_t dest_slot, std::uint32_t rights) {
    return sys_cap_derive(cap, cap, dest_slot, rights, 0);
}

inline std::uint32_t sys_pagetable_create(std::uint32_t ram_cap, std::uint32_t level) {
    return sys_pagetable_alloc(ram_cap, level);
}

inline std::uint32_t sys_irq_get(std::uint32_t irq_cnode_cap, std::uint8_t vector) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_irq_get(irq_cnode_cap, vector, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline std::uint32_t sys_irq_configure_budget_ep(std::uint32_t irq_handler_cap, std::uint64_t budget_us) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_irq_configure_budget(irq_handler_cap, budget_us, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline std::uint32_t sys_ioport_create(std::uint32_t parent_ioport_cap, std::uint32_t ram_cap, std::uint16_t base_port, std::uint32_t port_count) {
    (void)ram_cap;
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_ioport_create(parent_ioport_cap, base_port, port_count, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline int sys_cspace_create(std::uint32_t ram_cap, std::uint32_t target_cspace, std::uint32_t target_slot) {
    return sys_ram_retype(ram_cap, ObjectType::CNode, 12, target_cspace, target_slot);
}

inline std::uint32_t sys_cspace_create(std::uint32_t ram_cap) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_cspace_create(ram_cap, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline int sys_notification_create(std::uint32_t ram_cap, std::uint32_t target_cspace, std::uint32_t target_slot) {
    return sys_ram_retype(ram_cap, ObjectType::RecvNotification, 0, target_cspace, target_slot);
}

inline std::uint32_t sys_notification_create(std::uint32_t ram_cap) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_notification_create(ram_cap, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline std::uint32_t sys_notification_create_sender(std::uint32_t recv_notif_cap,
                                                    CapRights requested_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
                                                    std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_notification_create_sender_in(recv_notif_cap, CAP_SELF_CSPACE, slot,
                                                requested_rights.raw(), mask_lo, mask_hi);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

inline int sys_notification_create_pair(std::uint32_t ram_cap, std::uint32_t* out_send, std::uint32_t* out_recv,
                                        std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) {
    if (!out_send || !out_recv) return SYS_ERR_INVALID;
    std::uint32_t recv_cap = sys_notification_create(ram_cap);
    if (recv_cap == INVALID_CAP_ID) return SYS_ERR_NO_MEMORY;
    std::uint32_t send_cap = sys_notification_create_sender(
        recv_cap, CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL), mask_lo, mask_hi);
    if (send_cap == INVALID_CAP_ID) {
        sys_cap_delete(recv_cap);
        return SYS_ERR_NO_MEMORY;
    }
    *out_send = send_cap;
    *out_recv = recv_cap;
    return 0;
}

inline std::uint32_t sys_tcb_create(std::uint32_t ram_cap) {
    return sys_ram_retype(ram_cap, ObjectType::TCB, 0);
}

inline std::uint32_t sys_sched_node_create(std::uint32_t ram_cap) {
    return sys_ram_retype(ram_cap, ObjectType::SchedNode, 0);
}

inline int sys_cnode_create(std::uint32_t ram_cap, std::uint8_t size_bits, std::uint32_t target_cspace, std::uint32_t target_slot) {
    return sys_ram_retype(ram_cap, ObjectType::CNode, size_bits, target_cspace, target_slot);
}

inline std::uint32_t sys_cnode_create(std::uint32_t ram_cap, std::uint8_t size_bits) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;

    int res = sys_cnode_create(ram_cap, size_bits, CAP_SELF_CSPACE, slot);
    if (res != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

// ============================================================================
// C++ RAII helpers for Linear & Once Capabilities
// ============================================================================

template <typename Tag = void>
class LinearCap {
private:
    std::uint32_t slot_{INVALID_CAP_ID};

public:
    LinearCap() = default;
    explicit LinearCap(std::uint32_t slot) : slot_(slot) {}

    ~LinearCap() {
        reset();
    }

    LinearCap(const LinearCap&) = delete;
    LinearCap& operator=(const LinearCap&) = delete;

    LinearCap(LinearCap&& other) noexcept : slot_(other.slot_) {
        other.slot_ = INVALID_CAP_ID;
    }

    LinearCap& operator=(LinearCap&& other) noexcept {
        if (this != &other) {
            reset();
            slot_ = other.slot_;
            other.slot_ = INVALID_CAP_ID;
        }
        return *this;
    }

    bool isValid() const { return slot_ != INVALID_CAP_ID; }
    std::uint32_t get() const { return slot_; }

    std::uint32_t release() {
        std::uint32_t s = slot_;
        slot_ = INVALID_CAP_ID;
        return s;
    }

    void reset(std::uint32_t new_slot = INVALID_CAP_ID) {
        if (slot_ != INVALID_CAP_ID && slot_ != 0) {
            sys_cap_delete(slot_);
        }
        slot_ = new_slot;
    }

    // Relocate capability via Copy + Delete
    bool moveTo(std::uint32_t dest_slot) {
        if (!isValid()) return false;
        if (sys_cap_copy(dest_slot, slot_, static_cast<std::uint32_t>(CapRights::ALL.raw())) == 0) {
            sys_cap_delete(slot_);
            slot_ = dest_slot;
            return true;
        }
        return false;
    }
};

template <typename Tag = void>
using ScopedCap = LinearCap<Tag>;

} // namespace oz

#include "cap_handle.hpp"

