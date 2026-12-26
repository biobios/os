#include "syscall.hpp"

namespace oz {

SysInvokeResult sys_invoke_ipc(std::uint64_t ctrl_rax, std::uint64_t ep_cptr,
                               std::uint64_t data0, std::uint64_t data1,
                               std::uint64_t data2, std::uint64_t data3,
                               std::uint64_t data4, std::uint64_t data5_or_send_cptr,
                               std::uint64_t recv_cptr) {
    if (ep_cptr != CPTR_ROOT) {
        auto sys_num = static_cast<Syscall>(ctrl_rax & SYSCALL_NUM_MASK);
        if (sys_num != Syscall::Reply) {
            ep_cptr = to_root_cptr(ep_cptr);
        }
    }
    IpcRegs regs{};
    regs.rax = ctrl_rax;
    regs.rdi = ep_cptr;
    regs.rsi = data0;
    regs.rdx = data1;
    regs.r10 = data2;
    regs.r8  = data3;
    regs.r9  = data4;
    regs.r12 = data5_or_send_cptr;
    regs.r13 = recv_cptr;

    sys_raw_ipc(&regs);

    SysInvokeResult res{};
    std::int64_t raw_rax = static_cast<std::int64_t>(regs.rax);
    if (raw_rax < 0) {
        res.code = raw_rax;
        res.has_cap = false;
    } else {
        res.code = 0;
        res.has_cap = (regs.rax & IPC_FLAG_ATTACH_CAP) != 0;
    }
    res.badge = regs.rdi;
    res.rsi   = regs.rsi;
    res.rdx   = regs.rdx;
    res.r10   = regs.r10;
    res.r8    = regs.r8;
    res.r9    = regs.r9;
    res.r12   = regs.r12;
    return res;
}

std::int64_t sys_cnode_identify_cptr(std::uint64_t cnode_cptr, std::uint64_t target_cptr, CapInfo* info) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              cnode_cptr,
                              static_cast<std::uint64_t>(CNodeOp::Identify),
                              target_cptr);
    if (res.code < 0) return res.code;
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<std::int64_t>(res.rsi);
    if (info) {
        info->type      = static_cast<std::uint8_t>(res.rdx & 0xFFULL);
        info->level     = static_cast<std::uint8_t>((res.rdx >> 8) & 0xFFULL);
        info->is_mapped = static_cast<std::uint8_t>((res.rdx >> 16) & 0xFFULL);
        info->padding   = 0;
        info->rights    = static_cast<std::uint32_t>((res.rdx >> 32) & 0xFFFFFFFFULL);
        info->size      = res.r10;
    }
    return 0;
}

std::int64_t sys_cnode_write_cptr(std::uint64_t cnode_cptr, const char* buf, std::size_t len) {
    if (!buf || len == 0) {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cnode_cptr,
                                  static_cast<std::uint64_t>(CNodeOp::Write),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }
    std::size_t offset = 0;
    while (offset < len) {
        std::size_t chunk = (len - offset > 32) ? 32 : (len - offset);
        std::uint64_t w[4] = {0, 0, 0, 0};
        for (std::size_t i = 0; i < chunk; ++i) {
            std::uint64_t byte = static_cast<std::uint8_t>(buf[offset + i]);
            w[i / 8] |= (byte << ((i % 8) * 8));
        }
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cnode_cptr,
                                  static_cast<std::uint64_t>(CNodeOp::Write),
                                  chunk,
                                  w[0], w[1], w[2], w[3],
                                  0);
        if (res.code < 0) return res.code;
        if (static_cast<std::int64_t>(res.rsi) < 0) return static_cast<std::int64_t>(res.rsi);
        offset += chunk;
    }
    return 0;
}

namespace {
    struct PtCacheEntry {
        std::uint32_t vspace_cap{0};
        std::uint32_t pt_cap{0};
        std::uint8_t  level{0}; // 1: PT, 2: PD, 3: PDPT
        bool          valid{false};
        std::uint64_t va_prefix{0};
    };
    constexpr std::size_t PT_CACHE_SIZE = 1024;
    PtCacheEntry g_pt_cache[PT_CACHE_SIZE];
} // namespace

void pt_cache_release_vspace(std::uint32_t vspace_cap) {
    for (std::size_t i = 0; i < PT_CACHE_SIZE; ++i) {
        if (g_pt_cache[i].valid && g_pt_cache[i].vspace_cap == vspace_cap) {
            sys_cap_delete(g_pt_cache[i].pt_cap);
            g_pt_cache[i].valid = false;
        }
    }
}

std::uint32_t pt_cache_delegate_vspace(std::uint32_t vspace_cap, std::uint32_t dest_cspace,
                                       std::uint32_t start_slot, std::uint32_t end_slot) {
    std::uint32_t next_slot = start_slot;
    for (std::size_t i = 0; i < PT_CACHE_SIZE && next_slot <= end_slot; ++i) {
        if (g_pt_cache[i].valid && g_pt_cache[i].vspace_cap == vspace_cap) {
            if (sys_cspace_cap_insert(dest_cspace, next_slot, g_pt_cache[i].pt_cap,
                                      static_cast<std::uint32_t>(CapRights::ALL.raw())) == 0) {
                next_slot++;
                sys_cap_delete(g_pt_cache[i].pt_cap);
            }
            g_pt_cache[i].valid = false;
        }
    }
    return next_slot;
}

extern "C" {

std::uint64_t syscall(std::uint64_t number, std::uint64_t arg1, std::uint64_t arg2, std::uint64_t arg3, std::uint64_t arg4, std::uint64_t arg5, std::uint64_t arg6) {
    IpcRegs regs{};
    regs.rax = number;
    regs.rdi = arg1;
    regs.rsi = arg2;
    regs.rdx = arg3;
    regs.r10 = arg4;
    regs.r8  = arg5;
    regs.r9  = arg6;
    regs.r12 = 0;
    regs.r13 = 0;
    sys_raw_ipc(&regs);
    return regs.rax;
}

std::int64_t sys_invoke(std::uint64_t receiver_cptr, std::uint64_t op_and_flags,
                        std::uint64_t arg1, std::uint64_t arg2,
                        std::uint64_t arg3, std::uint64_t arg4,
                        std::uint64_t arg5) {
    std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::NONE);
    SysInvokeResult res = sys_invoke_ipc(ctrl_rax, receiver_cptr, op_and_flags, arg1, arg2, arg3, arg4, arg5, 0);
    if (res.code < 0) return res.code;
    return static_cast<std::int64_t>(res.rsi);
}

void sys_exit(int status) {
    sys_notification_signal(
        CAP_EXIT_NOTIF,
        EXIT_NOTIF_EXITED_BIT | static_cast<std::uint64_t>(static_cast<std::uint32_t>(status))
    );
    sys_park();
}

void sys_park(std::uint32_t tcb_cap) {
    while (true) {
        sys_tcb_bind_sched_node(tcb_cap, 0);
        __asm__ volatile("pause");
    }
}

namespace {
    static inline std::uint64_t root_slot_cptr(std::uint32_t slot) {
        if (slot == INVALID_CAP_ID) return CPTR_NULL;
        if (slot < (1U << 12)) return encode_cptr(slot, 12);
        return static_cast<std::uint64_t>(slot);
    }

    static inline std::uint64_t frame_cap_to_cptr(std::uint64_t cap) {
        if (cap == INVALID_CAP_ID) return CPTR_NULL;
        if (cap < (1ULL << 12)) return encode_cptr(cap, 12);
        return cap;
    }

    std::uint64_t make_target_cptr(std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
        bool is_self = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE);
        if (is_self) return root_slot_cptr(target_slot);
        return compose_cptr(root_slot_cptr(target_cspace), target_slot, child_size_bits);
    }
} // namespace

int sys_ram_retype(std::uint32_t ram_cap, CapType target_type, std::uint64_t arg, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(ram_cap),
                              static_cast<std::uint64_t>(RamOp::Retype),
                              static_cast<std::uint64_t>(target_type),
                              arg,
                              0, 0, 0,
                              dest_cptr);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_ram_slice(std::uint32_t ram_cap, std::uint64_t page_count, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(ram_cap),
                              static_cast<std::uint64_t>(RamOp::Slice),
                              page_count,
                              0, 0, 0, 0,
                              dest_cptr);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_ram_reset(std::uint32_t ram_cap) {
    return static_cast<int>(sys_invoke(root_slot_cptr(ram_cap), static_cast<std::uint64_t>(RamOp::Reset)));
}

int sys_ram_get_info(std::uint32_t ram_cap, std::uint64_t* out_total_bytes, std::uint64_t* out_remaining_bytes, std::uint64_t* out_remaining_pages) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(ram_cap),
                              static_cast<std::uint64_t>(RamOp::GetInfo));
    if (res.code != 0) return static_cast<int>(res.code);
    if (res.rsi != 0) return static_cast<int>(res.rsi);
    if (out_total_bytes) *out_total_bytes = res.rdx;
    if (out_remaining_bytes) *out_remaining_bytes = res.r10;
    if (out_remaining_pages) *out_remaining_pages = res.r8;
    return 0;
}

int sys_frame_derive_subframe(std::uint32_t frame_cap, std::uint64_t offset_pages, std::uint64_t count_pages, std::uint32_t req_rights, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(frame_cap),
                              static_cast<std::uint64_t>(FrameOp::DeriveSubFrame),
                              offset_pages,
                              count_pages,
                              req_rights,
                              0, 0,
                              dest_cptr);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

static inline bool is_valid_endpoint_pair(ChannelMode m0, ChannelMode m1) {
    auto is_valid_mode = [](ChannelMode m) {
        return m == ChannelMode::BLOCKING || m == ChannelMode::CALL_NONBLOCK;
    };
    if (!is_valid_mode(m0) || !is_valid_mode(m1)) return false;
    if (m0 == ChannelMode::CALL_NONBLOCK && m1 == ChannelMode::CALL_NONBLOCK) return false;
    return true;
}

int sys_endpoint_create(std::uint32_t ram_cap,
                        std::uint32_t target_cs0, std::uint32_t slot0,
                        std::uint32_t target_cs1, std::uint32_t slot1,
                        ChannelMode mode0, ChannelMode mode1) {
    if (!is_valid_endpoint_pair(mode0, mode1)) return -1;
    (void)mode1;
    // slot0: sender, slot1: receiver
    int res = sys_ram_retype(ram_cap, CapType::RecvEndpoint, 0, target_cs1, slot1);
    if (res != 0) return res;

    std::uint64_t recv_cptr = make_target_cptr(target_cs1, slot1, 12);
    std::uint64_t dest_cptr = make_target_cptr(target_cs0, slot0, 12);

    return sys_recv_endpoint_create_sender(recv_cptr, dest_cptr, CapRights::ALL, 0, static_cast<std::uint64_t>(mode0));
}

bool sys_call(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t recv_slot) {
    return sys_call_ext(cap_id, send_msg, recv_msg, 0, recv_slot) == 0;
}

bool sys_call_recv_cap(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t* out_slot) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return false;

    int ret = sys_call_ext(cap_id, send_msg, recv_msg, 0, slot);
    if (ret == 0) {
        if (recv_msg && recv_msg->has_cap) {
            recv_msg->transferred_cap = slot;
            if (out_slot) *out_slot = slot;
        } else {
            g_slot_allocator.free(slot);
            if (recv_msg) recv_msg->transferred_cap = 0;
            if (out_slot) *out_slot = 0;
        }
        return true;
    }

    g_slot_allocator.free(slot);
    if (recv_msg) recv_msg->transferred_cap = 0;
    if (out_slot) *out_slot = 0;
    return false;
}

int sys_call_ext(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t flags, std::uint32_t recv_slot) {
    std::uint32_t effective_slot = (recv_slot == IPC_RECV_SLOT_NONE) ? 0 : recv_slot;
    bool has_send_cap = (send_msg && send_msg->has_cap);
    IpcSendCapMode cap_mode = has_send_cap ? IpcSendCapMode::COPY : IpcSendCapMode::NONE;
    std::uint64_t send_cptr = (has_send_cap && send_msg->transferred_cap != 0)
        ? root_slot_cptr(send_msg->transferred_cap)
        : CPTR_NULL;
    std::uint64_t recv_cptr = (effective_slot != 0)
        ? root_slot_cptr(effective_slot)
        : CPTR_NULL;

    bool nonblock = (flags & IPC_FLAG_NONBLOCK) != 0;
    std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::Call, nonblock, cap_mode);

    std::uint64_t d0 = send_msg ? send_msg->data[0] : 0;
    std::uint64_t d1 = send_msg ? send_msg->data[1] : 0;
    std::uint64_t d2 = send_msg ? send_msg->data[2] : 0;
    std::uint64_t d3 = send_msg ? send_msg->data[3] : 0;
    std::uint64_t d4 = send_msg ? send_msg->data[4] : 0;

    SysInvokeResult res = sys_invoke_ipc(ctrl_rax, root_slot_cptr(cap_id), d0, d1, d2, d3, d4, send_cptr, recv_cptr);
    if (res.code == 0) {
        if (recv_msg) {
            recv_msg->data[0] = res.rsi;
            recv_msg->data[1] = res.rdx;
            recv_msg->data[2] = res.r10;
            recv_msg->data[3] = res.r8;
            recv_msg->data[4] = res.r9;
            recv_msg->badge = res.badge;
            recv_msg->has_cap = res.has_cap;
            recv_msg->transferred_cap = res.has_cap ? effective_slot : 0;
        }
        return 0;
    }
    return static_cast<int>(res.code);
}

int sys_reply_and_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t flags, std::uint32_t recv_slot) {
    std::uint32_t effective_slot = (recv_slot == IPC_RECV_SLOT_NONE) ? 0 : recv_slot;
    bool has_reply_cap = (reply_msg && reply_msg->has_cap);
    bool copy_delete = (flags & IPC_FLAG_CAP_COPY_DELETE) != 0;
    IpcSendCapMode cap_mode = has_reply_cap
        ? (copy_delete ? IpcSendCapMode::COPY_DELETE : IpcSendCapMode::COPY)
        : IpcSendCapMode::NONE;
    std::uint64_t send_cptr = (has_reply_cap && reply_msg->transferred_cap != 0)
        ? root_slot_cptr(reply_msg->transferred_cap)
        : CPTR_NULL;

    bool nonblock = (flags & IPC_FLAG_NONBLOCK) != 0;
    Syscall sys_num;
    if (reply_msg != nullptr && recv_msg != nullptr) {
        sys_num = Syscall::ReplyRecv;
    } else if (reply_msg != nullptr) {
        sys_num = Syscall::Reply;
    } else {
        sys_num = Syscall::Recv;
    }

    std::uint64_t target_ep_cptr = (sys_num == Syscall::Reply) ? CPTR_NULL : root_slot_cptr(ep_cap);
    std::uint64_t recv_cptr = (recv_msg != nullptr && effective_slot != 0)
        ? root_slot_cptr(effective_slot)
        : CPTR_NULL;

    std::uint64_t ctrl_rax = pack_ipc_ctrl(sys_num, nonblock, cap_mode);

    std::uint64_t d0 = reply_msg ? reply_msg->data[0] : 0;
    std::uint64_t d1 = reply_msg ? reply_msg->data[1] : 0;
    std::uint64_t d2 = reply_msg ? reply_msg->data[2] : 0;
    std::uint64_t d3 = reply_msg ? reply_msg->data[3] : 0;
    std::uint64_t d4 = reply_msg ? reply_msg->data[4] : 0;

    SysInvokeResult res = sys_invoke_ipc(ctrl_rax, target_ep_cptr, d0, d1, d2, d3, d4, send_cptr, recv_cptr);
    if (res.code == 0) {
        if (recv_msg) {
            recv_msg->data[0] = res.rsi;
            recv_msg->data[1] = res.rdx;
            recv_msg->data[2] = res.r10;
            recv_msg->data[3] = res.r8;
            recv_msg->data[4] = res.r9;
            recv_msg->badge = res.badge;
            recv_msg->has_cap = res.has_cap;
            recv_msg->transferred_cap = res.has_cap ? effective_slot : 0;
        }
        return 0;
    }
    return static_cast<int>(res.code);
}

int sys_reply_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t recv_slot) {
    return sys_reply_and_recv(ep_cap, reply_msg, recv_msg, 0, recv_slot);
}

std::size_t sys_write(const char* str) {
    if (!str) return 0;
    sys_debug_print(str);
    return 0;
}


static inline std::size_t pt_cache_hash(std::uint32_t vspace_cap, std::uint8_t level, std::uint64_t va_prefix) {
    std::uint64_t h = (static_cast<std::uint64_t>(vspace_cap) << 32) ^ (static_cast<std::uint64_t>(level) << 24) ^ va_prefix;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return static_cast<std::size_t>(h & (PT_CACHE_SIZE - 1));
}

static std::uint32_t cache_lookup(std::uint32_t vspace_cap, std::uint8_t level, std::uint64_t va_prefix) {
    std::size_t start_idx = pt_cache_hash(vspace_cap, level, va_prefix);
    for (std::size_t step = 0; step < PT_CACHE_SIZE; ++step) {
        std::size_t i = (start_idx + step) & (PT_CACHE_SIZE - 1);
        if (!g_pt_cache[i].valid) {
            return 0; // Empty slot: not found
        }
        if (g_pt_cache[i].vspace_cap == vspace_cap &&
            g_pt_cache[i].level == level &&
            g_pt_cache[i].va_prefix == va_prefix) {
            return g_pt_cache[i].pt_cap;
        }
    }
    return 0;
}

static void cache_insert(std::uint32_t vspace_cap, std::uint8_t level, std::uint64_t va_prefix, std::uint32_t pt_cap) {
    std::size_t start_idx = pt_cache_hash(vspace_cap, level, va_prefix);
    for (std::size_t step = 0; step < PT_CACHE_SIZE; ++step) {
        std::size_t i = (start_idx + step) & (PT_CACHE_SIZE - 1);
        if (!g_pt_cache[i].valid) {
            g_pt_cache[i].vspace_cap = vspace_cap;
            g_pt_cache[i].level = level;
            g_pt_cache[i].va_prefix = va_prefix;
            g_pt_cache[i].pt_cap = pt_cap;
            g_pt_cache[i].valid = true;
            return;
        }
        if (g_pt_cache[i].vspace_cap == vspace_cap &&
            g_pt_cache[i].level == level &&
            g_pt_cache[i].va_prefix == va_prefix) {
            g_pt_cache[i].pt_cap = pt_cap;
            return;
        }
    }
    // Cache is full: never evict existing entries to avoid permanent SYS_ERR_BUSY map failures
}

int sys_pagetable_map(std::uint32_t parent_pt_cap, std::uint32_t index, std::uint32_t child_pt_cap) {
    if (index >= 512) {
        return -1;
    }
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(parent_pt_cap),
                              static_cast<std::uint64_t>(PTOp::MapTable),
                              index,
                              0, 0, 0,
                              root_slot_cptr(child_pt_cap),
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_pagetable_map_frame(std::uint32_t pt_cap, std::uint32_t index, std::uint64_t frame_cap, std::uint64_t flags, std::uint64_t page_offset) {
    if (index >= 512) {
        return -1;
    }
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(pt_cap),
                              static_cast<std::uint64_t>(PTOp::MapFrame),
                              index,
                              page_offset,
                              flags,
                              0,
                              frame_cap_to_cptr(frame_cap),
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_pt_unmap(std::uint32_t pt_cap, std::uint64_t index) {
    return static_cast<int>(sys_invoke(root_slot_cptr(pt_cap), static_cast<std::uint64_t>(PTOp::Unmap), index));
}

static int cap_identify_cptr(std::uint64_t target_cptr, CapInfo* info) {
    return static_cast<int>(sys_cnode_identify_cptr(CPTR_ROOT, target_cptr, info));
}

int sys_cap_identify(std::uint32_t cap_id, CapInfo* info) {
    return cap_identify_cptr(root_slot_cptr(cap_id), info);
}

std::uint32_t sys_pagetable_alloc(std::uint32_t ram_cap, std::uint32_t level) {
    CapType t = (level == 4) ? CapType::VSpace : CapType::PageTable;
    return sys_ram_retype(ram_cap, t, level);
}

std::uint32_t sys_io_pagetable_alloc(std::uint32_t ram_cap, std::uint32_t level) {
    return sys_ram_retype(ram_cap, CapType::IOPageTable, level);
}

int sys_iopt_map_table(std::uint32_t parent_iopt_cap, std::uint64_t index, std::uint32_t child_iopt_cap) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(parent_iopt_cap),
                              static_cast<std::uint64_t>(IOPTOp::MapTable),
                              index,
                              0, 0, 0,
                              root_slot_cptr(child_iopt_cap),
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_iopt_map_frame(std::uint32_t iopt_cap, std::uint64_t index, std::uint64_t frame_cap,
                       std::uint64_t io_flags, std::uint64_t page_offset) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(iopt_cap),
                              static_cast<std::uint64_t>(IOPTOp::MapFrame),
                              index,
                              page_offset,
                              io_flags,
                              0,
                              frame_cap_to_cptr(frame_cap),
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_iopt_unmap(std::uint32_t iopt_cap, std::uint64_t index) {
    return static_cast<int>(sys_invoke(root_slot_cptr(iopt_cap), static_cast<std::uint64_t>(IOPTOp::Unmap), index));
}

std::uint32_t sys_alloc_shared_pt(std::uint32_t ram_cap, std::size_t num_pages, std::uint64_t flags) {
    (void)flags;
    if (num_pages == 0) return INVALID_CAP_ID;
    return sys_frame_alloc(ram_cap, num_pages);
}

std::uint32_t sys_ensure_intermediate_pt(std::uint32_t vspace_cap, std::uint32_t ram_cap, std::uint64_t virt_addr, std::uint32_t target_level) {
    return sys_ensure_intermediate_pt_cptr(vspace_cap, root_slot_cptr(ram_cap), virt_addr, target_level);
}


int sys_vspace_ensure_pagetables_range(std::uint32_t vspace_cap, std::uint32_t ram_cap,
                                       std::uint64_t start_vaddr, std::uint64_t size) {
    std::uint64_t end_vaddr = start_vaddr + size;
    std::uint64_t cur = start_vaddr & ~0xFFFULL;
    while (cur < end_vaddr) {
        if (sys_ensure_intermediate_pt(vspace_cap, ram_cap, cur, 1) == static_cast<std::uint32_t>(-1)) {
            return -1;
        }
        cur += 0x200000ULL;
    }
    return 0;
}

int sys_vspace_map_with_pagetables(std::uint32_t vspace_cap, std::uint32_t ram_cap,
                                   std::uint32_t cap, std::uint64_t virt_addr,
                                   std::uint64_t flags, std::uint64_t size) {
    return sys_vspace_map_with_pagetables_cptr(vspace_cap, root_slot_cptr(ram_cap), root_slot_cptr(cap), virt_addr, flags, size);
}

int sys_vspace_map(std::uint32_t vspace_cap, std::uint32_t frame_cap,
                   std::uint64_t virt_addr, std::uint64_t flags) {
    return sys_vspace_map_with_pagetables(vspace_cap, CAP_RAM, frame_cap, virt_addr, flags, 4096);
}

int sys_vspace_unmap(std::uint32_t vspace_cap, std::uint64_t virt_addr) {
    if (virt_addr < 4096) return SYS_ERR_INVALID;
    std::uint64_t prefix_pt = (virt_addr >> 21) & 0x7FFFFFFULL;
    std::uint32_t pt_cap = cache_lookup(vspace_cap, 1, prefix_pt);
    if (pt_cap == 0) return SYS_ERR_INVALID;
    return sys_pt_unmap(pt_cap, (virt_addr >> 12) & 0x1FFULL);
}

int sys_vspace_unmap_range(std::uint32_t vspace_cap, std::uint64_t start_virt_addr, std::uint64_t size) {
    std::uint64_t num_pages = (size + 4095) / 4096;
    int last_err = 0;
    for (std::uint64_t p = 0; p < num_pages; ++p) {
        int r = sys_vspace_unmap(vspace_cap, start_virt_addr + p * 4096);
        if (r != 0 && last_err == 0) last_err = r;
    }
    return last_err;
}

std::uint64_t sys_frame_phys_addr(std::uint32_t frame_cap) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), root_slot_cptr(frame_cap), static_cast<std::uint64_t>(FrameOp::GetPhys));
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

std::uint64_t sys_frame_size(std::uint32_t frame_cap) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), root_slot_cptr(frame_cap), static_cast<std::uint64_t>(FrameOp::GetSize));
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

int sys_debug_write(const char* buf, std::size_t len) {
    if (!buf || len == 0) return 0;
    return static_cast<int>(sys_cnode_write_cptr(CPTR_ROOT, buf, len));
}

void sys_debug_print(const char* str) {
    if (!str) return;
    std::size_t len = 0;
    while (str[len] != '\0') ++len;
    sys_debug_write(str, len);
}

int sys_cap_mint(std::uint32_t target_cspace, std::uint32_t target_slot, std::uint32_t src_cap, std::uint32_t new_rights, std::uint64_t badge, std::uint8_t child_size_bits, std::uint64_t badge_hi) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Mint), dest_cptr, root_slot_cptr(src_cap), new_rights, badge, badge_hi));
}

int sys_cap_revoke(std::uint32_t cap_id) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Revoke), root_slot_cptr(cap_id)));
}

int sys_cap_delete(std::uint32_t cap_id) {
    int res = static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Delete), root_slot_cptr(cap_id)));
    if (res == 0 && cap_id < CSpaceSlotAllocator::MAX_SLOTS) {
        g_slot_allocator.free(cap_id);
    }
    return res;
}

int sys_cnode_derive(std::uint32_t cnode, std::uint32_t src_cap, std::uint32_t dest_slot, std::uint32_t rights) {
    std::uint64_t cn_cptr = (cnode == 0 || cnode == CAP_SELF_CSPACE) ? CPTR_ROOT : root_slot_cptr(cnode);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              cn_cptr,
                              static_cast<std::uint64_t>(CNodeOp::Derive),
                              root_slot_cptr(src_cap),
                              rights,
                              0, 0, 0,
                              root_slot_cptr(dest_slot));
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_cap_derive(std::uint32_t receiver, std::uint32_t parent_cap, std::uint32_t dest_slot, std::uint32_t rights, std::uint64_t badge, std::uint64_t badge_hi) {
    bool is_self = (parent_cap == 0 || parent_cap == receiver);
    IpcSendCapMode mode = is_self ? IpcSendCapMode::NONE : IpcSendCapMode::COPY_REVOKE;
    std::uint64_t send_cptr = is_self ? 0 : root_slot_cptr(parent_cap);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, mode),
                              root_slot_cptr(receiver),
                              static_cast<std::uint64_t>(GENERIC_OP_DERIVE),
                              rights,
                              badge,
                              badge_hi, 0,
                              send_cptr,
                              root_slot_cptr(dest_slot));
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_tcb_set_cspace(std::uint32_t tcb_cap, std::uint32_t cspace_cap, std::uint32_t rights_mask) {
    std::uint64_t cs = (cspace_cap == 0 || cspace_cap == CAP_SELF_CSPACE)
                         ? root_slot_cptr(CAP_SELF_CSPACE)
                         : root_slot_cptr(cspace_cap);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::SetCSpace),
                              static_cast<std::uint64_t>(rights_mask), 0, 0, 0,
                              cs,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_tcb_set_vspace(std::uint32_t tcb_cap, std::uint32_t vspace_cap) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::SetVSpace),
                              0, 0, 0, 0,
                              root_slot_cptr(vspace_cap),
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_tcb_set_context(std::uint32_t tcb_cap, std::uint64_t rip, std::uint64_t user_rsp) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::SetContext),
                              rip,
                              user_rsp);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_tcb_configure(std::uint32_t tcb_cap, std::uint32_t cspace_cap,
                      std::uint32_t vspace_cap, std::uint64_t rip,
                      std::uint64_t user_rsp) {
    int err = sys_tcb_set_cspace(tcb_cap, cspace_cap);
    if (err != 0) return err;
    err = sys_tcb_set_vspace(tcb_cap, vspace_cap);
    if (err != 0) return err;
    return sys_tcb_set_context(tcb_cap, rip, user_rsp);
}

int sys_tcb_set_fault_endpoint(std::uint32_t tcb_cap, std::uint32_t ep_cap, std::uint32_t exception_mask) {
    bool bind = (ep_cap != 0 && ep_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::SetFaultEp),
                              static_cast<std::uint64_t>(exception_mask),
                              0, 0, 0,
                              bind ? root_slot_cptr(ep_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_tcb_set_fault_notification(std::uint32_t tcb_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    bool bind = (notif_cap != 0 && notif_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::SetFaultNotif),
                              mask_lo,
                              mask_hi, 0, 0,
                              bind ? root_slot_cptr(notif_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_tcb_resume_fault(std::uint32_t tcb_cap) {
    return static_cast<int>(sys_invoke(root_slot_cptr(tcb_cap), static_cast<std::uint64_t>(TCBOp::ResumeFault)));
}

int sys_tcb_get_fault_info(std::uint32_t tcb_cap, TcbFaultInfo* out_info) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::GetFaultInfo));
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_info) {
        out_info->vector     = res.rdx;
        out_info->error_code = res.r10;
        out_info->fault_addr = res.r8;
        out_info->rip        = res.r9;
        out_info->rsp        = res.r12;
    }
    return 0;
}

int sys_cspace_cap_insert(std::uint32_t cspace_cap, std::uint32_t target_slot,
                          std::uint32_t src_cap, std::uint32_t rights, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = make_target_cptr(cspace_cap, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, root_slot_cptr(src_cap), rights));
}

std::uint32_t sys_vspace_create(std::uint32_t ram_cap) {
    return sys_pagetable_alloc(ram_cap, 4);
}

int sys_ioport_create(std::uint32_t parent_ioport_cap, std::uint16_t base_port, std::uint32_t port_count, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(parent_ioport_cap),
                              static_cast<std::uint64_t>(IOPortOp::Create),
                              base_port,
                              port_count,
                              0, 0, 0,
                              dest_cptr);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

std::uint64_t sys_ioport_read(std::uint32_t ioport_cap, std::uint16_t port, std::uint32_t width) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), root_slot_cptr(ioport_cap), static_cast<std::uint64_t>(IOPortOp::In), port, width);
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

int sys_ioport_write(std::uint32_t ioport_cap, std::uint16_t port, std::uint64_t value, std::uint32_t width) {
    return static_cast<int>(sys_invoke(root_slot_cptr(ioport_cap), static_cast<std::uint64_t>(IOPortOp::Out), port, width, value));
}

int sys_cap_copy(std::uint32_t dest_slot, std::uint32_t src_slot, std::uint32_t rights) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), root_slot_cptr(dest_slot), root_slot_cptr(src_slot), rights));
}

int sys_notification_signal(std::uint32_t send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(sys_invoke(root_slot_cptr(send_notif_cap), static_cast<std::uint64_t>(SendNotificationOp::Signal), mask_lo, mask_hi));
}

int sys_notification_wait(std::uint32_t recv_notif_cap, std::uint64_t* out_lo, std::uint64_t* out_hi) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), root_slot_cptr(recv_notif_cap), static_cast<std::uint64_t>(RecvNotificationOp::Wait));
    if (res.code == 0 && res.rsi == 0) {
        if (out_lo) *out_lo = res.rdx;
        if (out_hi) *out_hi = res.r10;
        return 0;
    }
    if (out_lo) *out_lo = 0;
    if (out_hi) *out_hi = 0;
    return static_cast<int>(res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi));
}

int sys_endpoint_bind_notification(std::uint32_t ep_cap, std::uint32_t send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    if (!send_notif_cap || send_notif_cap == INVALID_CAP_ID) {
        return sys_recv_endpoint_unbind_notification(root_slot_cptr(ep_cap));
    }
    return sys_recv_endpoint_bind_notification(root_slot_cptr(ep_cap), root_slot_cptr(send_notif_cap), mask_lo, mask_hi);
}

int sys_notification_poll(std::uint32_t recv_notif_cap, std::uint64_t* out_lo, std::uint64_t* out_hi) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), root_slot_cptr(recv_notif_cap), static_cast<std::uint64_t>(RecvNotificationOp::Poll));
    if (res.code == 0 && res.rsi == 0) {
        if (out_lo) *out_lo = res.rdx;
        if (out_hi) *out_hi = res.r10;
        return 0;
    }
    if (out_lo) *out_lo = 0;
    if (out_hi) *out_hi = 0;
    return static_cast<int>(res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi));
}

int sys_notification_bind_parent(std::uint32_t child_recv_notif_cap, std::uint32_t parent_send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    if (parent_send_notif_cap == 0 || parent_send_notif_cap == INVALID_CAP_ID) {
        return SYS_ERR_INVALID_CPTR;
    }
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(child_recv_notif_cap),
                              static_cast<std::uint64_t>(RecvNotificationOp::BindParent),
                              mask_lo,
                              mask_hi, 0, 0,
                              root_slot_cptr(parent_send_notif_cap),
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_notification_unbind_parent(std::uint32_t child_recv_notif_cap) {
    return static_cast<int>(sys_invoke(root_slot_cptr(child_recv_notif_cap), static_cast<std::uint64_t>(RecvNotificationOp::UnbindParent)));
}

int sys_notification_create_sender_in(std::uint32_t recv_notif_cap, std::uint32_t target_cspace, std::uint32_t target_slot,
                                    std::uint32_t requested_rights, std::uint64_t mask_lo, std::uint64_t mask_hi,
                                    std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return sys_recv_notification_create_sender(
        root_slot_cptr(recv_notif_cap), dest_cptr, CapRights::from_raw(requested_rights), mask_lo, mask_hi);
}

int sys_tcb_cancel_ipc(std::uint32_t tcb_cap) {
    return static_cast<int>(sys_invoke(root_slot_cptr(tcb_cap), static_cast<std::uint64_t>(TCBOp::CancelIPC)));
}

int sys_tcb_get_cpu_time(std::uint32_t tcb_cap, std::uint64_t* out_cycles) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::GetCPUTime));
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_cycles) *out_cycles = res.rdx;
    return 0;
}

int sys_tcb_bind_sched_node(std::uint32_t tcb_cap, std::uint32_t sched_cap) {
    bool bind = (sched_cap != 0 && sched_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::BindSchedNode),
                              0, 0, 0, 0,
                              bind ? root_slot_cptr(sched_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_sched_node_bind_notification(std::uint32_t sched_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    bool bind = (notif_cap != 0 && notif_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(sched_cap),
                              static_cast<std::uint64_t>(SchedNodeOp::BindNotif),
                              mask_lo,
                              mask_hi, 0, 0,
                              bind ? root_slot_cptr(notif_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_sched_node_get_state(std::uint32_t sched_cap, SchedNodeStateInfo* out_info) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(sched_cap),
                              static_cast<std::uint64_t>(SchedNodeOp::GetState),
                              0);
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_info) {
        out_info->state          = unpack_sched_node_state(res.rdx);
        out_info->dispatch_state = unpack_sched_node_dispatch_state(res.rdx);
        out_info->is_infinite    = unpack_sched_node_is_infinite(res.rdx);
        out_info->has_callee     = unpack_sched_node_has_callee(res.rdx);
        out_info->has_tcb        = unpack_sched_node_has_tcb(res.rdx);
        out_info->remaining_us   = res.r10;
    }
    return 0;
}

std::int64_t sys_sched_node_switch(std::uint32_t caller_sched_cap, std::uint32_t callee_sched_cap, std::uint64_t time_limit_us) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(caller_sched_cap),
                              static_cast<std::uint64_t>(SchedNodeOp::Switch),
                              time_limit_us,
                              0, 0, 0,
                              root_slot_cptr(callee_sched_cap),
                              0);
    return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
}

int sys_irq_configure_budget(std::uint32_t irq_handler_cap, std::uint64_t budget_us, std::uint64_t per_irq_limit_us) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(irq_handler_cap),
                              static_cast<std::uint64_t>(IRQOp::ConfigureBudget),
                              budget_us,
                              per_irq_limit_us,
                              0, 0, 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_irq_trigger(std::uint32_t irq_handler_cap) {
    return static_cast<int>(sys_invoke(root_slot_cptr(irq_handler_cap), static_cast<std::uint64_t>(IRQOp::Trigger)));
}

int sys_irq_get(std::uint32_t irq_cnode_cap, std::uint8_t vector, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, 12);
    std::uint64_t src_cptr = compose_cptr(root_slot_cptr(irq_cnode_cap), vector, 8);
    if (dest_cptr == CPTR_NULL || src_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, src_cptr, CapRights::ALL.raw()));
}

int sys_irq_set_notification(std::uint32_t irq_handler_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    bool bind = (notif_cap != 0 && notif_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(irq_handler_cap),
                              static_cast<std::uint64_t>(IRQOp::SetNotification),
                              mask_lo,
                              mask_hi, 0, 0,
                              bind ? root_slot_cptr(notif_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_irq_set_budget_notif(std::uint32_t irq_handler_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    bool bind = (notif_cap != 0 && notif_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(irq_handler_cap),
                              static_cast<std::uint64_t>(IRQOp::SetBudgetNotif),
                              mask_lo,
                              mask_hi, 0, 0,
                              bind ? root_slot_cptr(notif_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_irq_bind_sched_node(std::uint32_t irq_handler_cap, std::uint32_t sched_cap) {
    bool bind = (sched_cap != 0 && sched_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(irq_handler_cap),
                              static_cast<std::uint64_t>(IRQOp::BindSchedNode),
                              0, 0, 0, 0,
                              bind ? root_slot_cptr(sched_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_irq_ack(std::uint32_t irq_handler_cap) {
    return static_cast<int>(sys_invoke(root_slot_cptr(irq_handler_cap), static_cast<std::uint64_t>(IRQOp::Ack)));
}

int sys_tcb_get_id(std::uint32_t tcb_cap, std::uint64_t* out_id) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(tcb_cap),
                              static_cast<std::uint64_t>(TCBOp::GetId));
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_id) *out_id = res.rdx;
    return 0;
}

} // extern "C"

static std::uint32_t pagetable_alloc_cptr(std::uint64_t ram_cptr, std::uint32_t level) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;
    CapType t = (level == 4) ? CapType::VSpace : CapType::PageTable;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              frame_cap_to_cptr(ram_cptr),
                              static_cast<std::uint64_t>(RamOp::Retype),
                              static_cast<std::uint64_t>(t),
                              level,
                              0, 0, 0,
                              encode_cptr(slot, 12));
    std::int64_t err = (res.code < 0) ? res.code : static_cast<std::int64_t>(res.rsi);
    if (err != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

std::uint32_t sys_ensure_intermediate_pt_cptr(std::uint32_t vspace_cap, std::uint64_t ram_cptr, std::uint64_t virt_addr, std::uint32_t target_level) {
    if (target_level < 1 || target_level > 3) return static_cast<std::uint32_t>(-1);

    std::uint64_t pml4_idx = (virt_addr >> 39) & 0x1FFULL;
    std::uint64_t pdpt_idx = (virt_addr >> 30) & 0x1FFULL;
    std::uint64_t pd_idx   = (virt_addr >> 21) & 0x1FFULL;

    // 1. Level 3 (PDPT)
    std::uint32_t pdpt_cap = cache_lookup(vspace_cap, 3, pml4_idx);
    if (pdpt_cap == 0) {
        pdpt_cap = pagetable_alloc_cptr(ram_cptr, 3);
        if (pdpt_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);
        int res = sys_pagetable_map(vspace_cap, static_cast<std::uint32_t>(pml4_idx), pdpt_cap);
        if (res != 0) {
            sys_cap_delete(pdpt_cap);
            return static_cast<std::uint32_t>(-1);
        }
        cache_insert(vspace_cap, 3, pml4_idx, pdpt_cap);
    }
    if (target_level == 3) return pdpt_cap;

    // 2. Level 2 (PD)
    std::uint64_t prefix_pd = (pml4_idx << 9) | pdpt_idx;
    std::uint32_t pd_cap = cache_lookup(vspace_cap, 2, prefix_pd);
    if (pd_cap == 0) {
        pd_cap = pagetable_alloc_cptr(ram_cptr, 2);
        if (pd_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);
        int res = sys_pagetable_map(pdpt_cap, static_cast<std::uint32_t>(pdpt_idx), pd_cap);
        if (res != 0) {
            sys_cap_delete(pd_cap);
            return static_cast<std::uint32_t>(-1);
        }
        cache_insert(vspace_cap, 2, prefix_pd, pd_cap);
    }
    if (target_level == 2) return pd_cap;

    // 3. Level 1 (PT)
    std::uint64_t prefix_pt = (prefix_pd << 9) | pd_idx;
    std::uint32_t pt_cap = cache_lookup(vspace_cap, 1, prefix_pt);
    if (pt_cap == 0) {
        pt_cap = pagetable_alloc_cptr(ram_cptr, 1);
        if (pt_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);
        int res = sys_pagetable_map(pd_cap, static_cast<std::uint32_t>(pd_idx), pt_cap);
        if (res != 0) {
            sys_cap_delete(pt_cap);
            return static_cast<std::uint32_t>(-1);
        }
        cache_insert(vspace_cap, 1, prefix_pt, pt_cap);
    }
    return pt_cap;
}

int sys_vspace_map_with_pagetables_cptr(std::uint32_t vspace_cap, std::uint64_t ram_cptr,
                                        std::uint64_t cap_cptr, std::uint64_t virt_addr,
                                        std::uint64_t flags, std::uint64_t size) {
    std::uint64_t norm_cap_cptr = frame_cap_to_cptr(cap_cptr);
    CapInfo info{};
    int id_res = cap_identify_cptr(norm_cap_cptr, &info);
    if (id_res != 0) {
        info.type = static_cast<std::uint8_t>(CapType::Frame);
        info.size = 4096;
    }

    if (info.type == static_cast<std::uint8_t>(CapType::Frame)) {
        std::uint64_t cap_pages = (info.size > 0) ? ((info.size + 4095) / 4096) : 1;
        std::uint64_t req_pages = (size > 0) ? ((size + 4095) / 4096) : cap_pages;
        std::uint64_t num_pages = (req_pages <= cap_pages) ? req_pages : cap_pages;
        for (std::uint64_t p = 0; p < num_pages; ++p) {
            std::uint64_t cur_virt = virt_addr + p * 4096;
            std::uint32_t pt_cap = sys_ensure_intermediate_pt_cptr(vspace_cap, ram_cptr, cur_virt, 1);
            if (pt_cap == static_cast<std::uint32_t>(-1)) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_vspace_unmap(vspace_cap, virt_addr + r * 4096);
                }
                return -1;
            }
            std::uint16_t pt_idx = static_cast<std::uint16_t>((cur_virt >> 12) & 0x1FFULL);
            int res = sys_pagetable_map_frame(pt_cap, pt_idx, norm_cap_cptr, flags, p);
            if (res != 0) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_vspace_unmap(vspace_cap, virt_addr + r * 4096);
                }
                return res;
            }
        }
        return 0;
    } else if (info.type == static_cast<std::uint8_t>(CapType::PageTable)) {
        if (info.level == 1 || info.level == 2) {
            std::uint32_t target_level = (info.level == 1) ? 2 : 3;
            std::uint32_t parent_pt_cap = sys_ensure_intermediate_pt_cptr(vspace_cap, ram_cptr, virt_addr, target_level);
            if (parent_pt_cap == static_cast<std::uint32_t>(-1)) return -1;
            std::uint16_t pt_idx = (info.level == 1)
                ? static_cast<std::uint16_t>((virt_addr >> 21) & 0x1FFULL)
                : static_cast<std::uint16_t>((virt_addr >> 30) & 0x1FFULL);
            auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                      root_slot_cptr(parent_pt_cap),
                                      static_cast<std::uint64_t>(PTOp::MapTable),
                                      pt_idx,
                                      0, 0, 0,
                                      norm_cap_cptr,
                                      0);
            return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
        }
    }
    return -1;
}

int sys_device_control_get_group_count(std::uint32_t dev_ctrl_cap, std::uint32_t* out_count,
                                       std::uint8_t* out_pt_levels, bool* out_iommu_enabled) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(dev_ctrl_cap),
                              static_cast<std::uint64_t>(DeviceControlOp::GetGroupCount));
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_count) *out_count = static_cast<std::uint32_t>(res.rdx);
    if (out_pt_levels) *out_pt_levels = static_cast<std::uint8_t>(res.r10);
    if (out_iommu_enabled) *out_iommu_enabled = (res.r8 != 0);
    return 0;
}

int sys_device_control_get_group_device_count(std::uint32_t dev_ctrl_cap, std::uint32_t group_id, std::uint32_t* out_count) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(dev_ctrl_cap),
                              static_cast<std::uint64_t>(DeviceControlOp::GetGroupDeviceCount),
                              group_id);
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_count) *out_count = static_cast<std::uint32_t>(res.rdx);
    return 0;
}

int sys_device_control_get_group_device_info(std::uint32_t dev_ctrl_cap, std::uint32_t group_id, std::uint32_t index,
                                             std::uint32_t* out_segment_bdf, std::uint32_t* out_vendor_device_id,
                                             std::uint32_t* out_class_code) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(dev_ctrl_cap),
                              static_cast<std::uint64_t>(DeviceControlOp::GetGroupDeviceInfo),
                              group_id,
                              index);
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_segment_bdf) *out_segment_bdf = static_cast<std::uint32_t>(res.rdx);
    if (out_vendor_device_id) *out_vendor_device_id = static_cast<std::uint32_t>(res.r10);
    if (out_class_code) *out_class_code = static_cast<std::uint32_t>(res.r8);
    return 0;
}

int sys_device_control_create_group(std::uint32_t dev_ctrl_cap, std::uint32_t group_id,
                                    std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(dev_ctrl_cap),
                              static_cast<std::uint64_t>(DeviceControlOp::CreateGroup),
                              group_id,
                              0, 0, 0, 0,
                              dest_cptr);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_iommu_group_bind_ioas(std::uint32_t group_cap, std::uint32_t root_iopt_cap) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                              root_slot_cptr(group_cap),
                              static_cast<std::uint64_t>(IommuGroupOp::BindIOAS),
                              0, 0, 0, 0,
                              root_slot_cptr(root_iopt_cap),
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_iommu_group_unbind_ioas(std::uint32_t group_cap) {
    return static_cast<int>(sys_invoke(root_slot_cptr(group_cap), static_cast<std::uint64_t>(IommuGroupOp::UnbindIOAS)));
}

int sys_iommu_group_create_device(std::uint32_t group_cap, std::uint32_t segment_bdf,
                                  std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(group_cap),
                              static_cast<std::uint64_t>(IommuGroupOp::CreateDevice),
                              segment_bdf,
                              0, 0, 0, 0,
                              dest_cptr);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_device_set_bus_master(std::uint32_t device_cap, bool enable) {
    return static_cast<int>(sys_invoke(root_slot_cptr(device_cap), static_cast<std::uint64_t>(DeviceOp::SetBusMaster), enable ? 1ULL : 0ULL));
}

int sys_device_derive_bar_frame(std::uint32_t device_cap, std::uint32_t bar_idx,
                                std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(device_cap),
                              static_cast<std::uint64_t>(DeviceOp::DeriveBarFrame),
                              bar_idx,
                              0, 0, 0, 0,
                              dest_cptr);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_device_read_config(std::uint32_t device_cap, std::uint16_t offset, std::uint8_t width, std::uint32_t* out_val) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(device_cap),
                              static_cast<std::uint64_t>(DeviceOp::ReadConfig),
                              offset,
                              width);
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_val) *out_val = static_cast<std::uint32_t>(res.rdx);
    return 0;
}

int sys_device_write_config(std::uint32_t device_cap, std::uint16_t offset, std::uint8_t width, std::uint32_t val) {
    return static_cast<int>(sys_invoke(root_slot_cptr(device_cap), static_cast<std::uint64_t>(DeviceOp::WriteConfig), offset, width, val));
}

int sys_device_reset(std::uint32_t device_cap, std::uint64_t phase) {
    return static_cast<int>(sys_invoke(root_slot_cptr(device_cap), static_cast<std::uint64_t>(DeviceOp::Reset), phase));
}

int sys_iommu_group_set_fault_notification(std::uint32_t group_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    bool bind = (notif_cap != 0 && notif_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(group_cap),
                              static_cast<std::uint64_t>(IommuGroupOp::SetFaultNotification),
                              mask_lo,
                              mask_hi, 0, 0,
                              bind ? root_slot_cptr(notif_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

int sys_iommu_group_get_last_fault(std::uint32_t group_cap, std::uint64_t* out_addr, std::uint64_t* out_info) {
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                              root_slot_cptr(group_cap),
                              static_cast<std::uint64_t>(IommuGroupOp::GetLastFault));
    if (res.code < 0) return static_cast<int>(res.code);
    if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<int>(res.rsi);
    if (out_addr) *out_addr = res.rdx;
    if (out_info) *out_info = res.r10;
    return 0;
}

int sys_device_configure_msi(std::uint32_t device_cap, std::uint32_t msi_index, std::uint32_t irq_handler_cap) {
    bool bind = (irq_handler_cap != 0 && irq_handler_cap != INVALID_CAP_ID);
    auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                              root_slot_cptr(device_cap),
                              static_cast<std::uint64_t>(DeviceOp::ConfigureMsi),
                              msi_index,
                              0, 0, 0,
                              bind ? root_slot_cptr(irq_handler_cap) : 0,
                              0);
    return res.code < 0 ? static_cast<int>(res.code) : static_cast<int>(res.rsi);
}

} // namespace oz
