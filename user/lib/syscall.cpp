#include "syscall.hpp"

namespace oz {

SysInvokeResult sys_invoke_ipc(std::uint64_t packed_rax, std::uint64_t ep_cptr,
                               std::uint64_t data0, std::uint64_t data1,
                               std::uint64_t data2, std::uint64_t data3,
                               std::uint64_t data4) {
    if (ep_cptr != CPTR_ROOT) {
        auto sys_num = static_cast<Syscall>(packed_rax & SYSCALL_NUM_MASK);
        if (sys_num != Syscall::Reply) {
            ep_cptr = to_root_cptr(ep_cptr);
        }
    }
    SysInvokeResult res{};
    register std::uint64_t r_rax __asm__("rax") = packed_rax;
    register std::uint64_t r_rdi __asm__("rdi") = ep_cptr;
    register std::uint64_t r_rsi __asm__("rsi") = data0;
    register std::uint64_t r_rdx __asm__("rdx") = data1;
    register std::uint64_t r_r10 __asm__("r10") = data2;
    register std::uint64_t r_r8  __asm__("r8")  = data3;
    register std::uint64_t r_r9  __asm__("r9")  = data4;

    __asm__ volatile (
        "syscall"
        : "+a"(r_rax), "+D"(r_rdi), "+S"(r_rsi), "+d"(r_rdx), "+r"(r_r10), "+r"(r_r8), "+r"(r_r9)
        :
        : "rcx", "r11", "memory"
    );

    std::int64_t raw_rax = static_cast<std::int64_t>(r_rax);
    if (raw_rax < 0) {
        res.code = raw_rax;
        res.has_cap = false;
    } else {
        res.code = 0;
        res.has_cap = (r_rax & IPC_FLAG_ATTACH_CAP) != 0;
    }
    res.badge = r_rdi;
    res.rsi = r_rsi;
    res.rdx = r_rdx;
    res.r10 = r_r10;
    res.r8  = r_r8;
    res.r9  = r_r9;
    return res;
}

extern "C" {

std::uint64_t syscall(std::uint64_t number, std::uint64_t arg1, std::uint64_t arg2, std::uint64_t arg3, std::uint64_t arg4, std::uint64_t arg5, std::uint64_t arg6) {
    std::uint64_t ret;
    register std::uint64_t r10 __asm__("r10") = arg4;
    register std::uint64_t r8  __asm__("r8")  = arg5;
    register std::uint64_t r9  __asm__("r9")  = arg6;
    register std::uint64_t rdx __asm__("rdx") = arg3;
    
    __asm__ volatile (
        "syscall"
        : "=a"(ret), "+d"(rdx)
        : "a"(number), "D"(arg1), "S"(arg2), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory"
    );
    return ret;
}

std::int64_t sys_invoke(std::uint64_t receiver_cptr, std::uint64_t op_and_flags,
                        std::uint64_t arg1, std::uint64_t arg2,
                        std::uint64_t arg3, std::uint64_t arg4) {
    std::uint64_t packed_rax = pack_ipc_rax(0, 0, Syscall::Call, false);
    SysInvokeResult res = sys_invoke_ipc(packed_rax, receiver_cptr, op_and_flags, arg1, arg2, arg3, arg4);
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
    while (1) {
        sys_tcb_bind_baton(tcb_cap, 0);
        __asm__ volatile("pause");
    }
}

namespace {
struct SlabCacheEntry {
    std::uint32_t ram_cap{INVALID_CAP_ID};
    std::uint32_t slab_cap{INVALID_CAP_ID};
    std::uint16_t slot_size{0};
};
constexpr std::size_t SLAB_CACHE_SIZE = 16;
SlabCacheEntry g_slab_cache[SLAB_CACHE_SIZE];
std::size_t g_slab_cache_evict_idx = 0;

std::uint64_t make_target_cptr(std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    bool is_self = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT);
    return is_self ? to_root_cptr(target_slot) : compose_cptr(target_cspace, target_slot, child_size_bits);
}
} // namespace

int sys_ram_retype(std::uint32_t ram_cap, ObjectType target_type, std::uint64_t arg, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(ram_cap, static_cast<std::uint64_t>(RamOp::Retype), static_cast<std::uint64_t>(target_type), arg, dest_cptr));
}

int sys_ram_slice(std::uint32_t ram_cap, std::uint64_t page_count, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(ram_cap, static_cast<std::uint64_t>(RamOp::Slice), page_count, dest_cptr));
}

int sys_ram_reset(std::uint32_t ram_cap) {
    int res = static_cast<int>(sys_invoke(ram_cap, static_cast<std::uint64_t>(RamOp::Reset)));
    if (res == 0) {
        for (std::size_t i = 0; i < SLAB_CACHE_SIZE; ++i) {
            if (g_slab_cache[i].ram_cap == ram_cap) {
                if (g_slab_cache[i].slab_cap != INVALID_CAP_ID && g_slab_cache[i].slab_cap < CSpaceSlotAllocator::MAX_SLOTS) {
                    g_slot_allocator.free(g_slab_cache[i].slab_cap);
                }
                g_slab_cache[i] = SlabCacheEntry{};
            }
        }
    }
    return res;
}

int sys_ram_get_info(std::uint32_t ram_cap, std::uint64_t* out_total_pages, std::uint64_t* out_remaining_pages) {
    auto res = sys_invoke_ipc(pack_ipc_rax(0, 0, Syscall::Call, false),
                              to_root_cptr(ram_cap),
                              static_cast<std::uint64_t>(RamOp::GetInfo));
    if (res.code != 0) return static_cast<int>(res.code);
    if (res.rsi != 0) return static_cast<int>(res.rsi);
    if (out_total_pages) *out_total_pages = res.rdx;
    if (out_remaining_pages) *out_remaining_pages = res.r10;
    return 0;
}

int sys_slab_create(std::uint32_t slab_cap, ObjectType target_type, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(slab_cap, static_cast<std::uint64_t>(SlabOp::Create), static_cast<std::uint64_t>(target_type), dest_cptr));
}

int sys_slab_reset(std::uint32_t slab_cap) {
    return static_cast<int>(sys_invoke(slab_cap, static_cast<std::uint64_t>(SlabOp::Reset)));
}

int sys_slab_alloc_from_ram(std::uint32_t ram_cap, ObjectType target_type, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint16_t slot_size = (target_type == ObjectType::TCB) ? 768 : 256;
    SlabCacheEntry* entry = nullptr;
    for (std::size_t i = 0; i < SLAB_CACHE_SIZE; ++i) {
        if (g_slab_cache[i].ram_cap == ram_cap && g_slab_cache[i].slot_size == slot_size) {
            entry = &g_slab_cache[i];
            break;
        }
    }

    if (entry && entry->slab_cap != INVALID_CAP_ID) {
        int res = sys_slab_create(entry->slab_cap, target_type, target_cspace, target_slot, child_size_bits);
        if (res == 0) return 0;
        if (res == SYS_ERR_NO_MEMORY) {
            sys_cap_delete(entry->slab_cap);
            entry->slab_cap = INVALID_CAP_ID;
        } else if (res == SYS_ERR_INVALID || res == SYS_ERR_INVALID_TYPE || res == SYS_ERR_INVALID_CPTR) {
            g_slot_allocator.free(entry->slab_cap);
            entry->slab_cap = INVALID_CAP_ID;
        } else {
            return res;
        }
    }

    if (!entry) {
        for (std::size_t i = 0; i < SLAB_CACHE_SIZE; ++i) {
            if (g_slab_cache[i].ram_cap == INVALID_CAP_ID) {
                entry = &g_slab_cache[i];
                break;
            }
        }
        if (!entry) {
            entry = &g_slab_cache[g_slab_cache_evict_idx];
            g_slab_cache_evict_idx = (g_slab_cache_evict_idx + 1) % SLAB_CACHE_SIZE;
            if (entry->slab_cap != INVALID_CAP_ID) {
                sys_cap_delete(entry->slab_cap);
            }
        }
        entry->ram_cap = ram_cap;
        entry->slot_size = slot_size;
        entry->slab_cap = INVALID_CAP_ID;
    }

    std::uint32_t new_slab = sys_ram_retype(ram_cap, ObjectType::ObjectSlab, slot_size);
    if (new_slab == INVALID_CAP_ID) {
        return SYS_ERR_NO_MEMORY;
    }
    entry->slab_cap = new_slab;
    return sys_slab_create(new_slab, target_type, target_cspace, target_slot, child_size_bits);
}

int sys_frame_derive_subframe(std::uint32_t frame_cap, std::uint64_t offset_pages, std::uint64_t count_pages, std::uint32_t req_rights, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(frame_cap, static_cast<std::uint64_t>(FrameOp::DeriveSubFrame), offset_pages, count_pages, req_rights, dest_cptr));
}

static inline bool is_valid_channel_pair(ChannelMode m0, ChannelMode m1) {
    if (static_cast<std::uint8_t>(m0) > 2 || static_cast<std::uint8_t>(m1) > 2) return false;
    if (m0 == ChannelMode::RECV_NONBLOCK && m1 == ChannelMode::RECV_NONBLOCK) return false;
    if (m0 == ChannelMode::CALL_NONBLOCK && m1 == ChannelMode::CALL_NONBLOCK) return false;
    return true;
}

int sys_channel_create(std::uint32_t ram_cap,
                       std::uint32_t target_cs0, std::uint32_t slot0,
                       std::uint32_t target_cs1, std::uint32_t slot1,
                       ChannelMode mode0, ChannelMode mode1) {
    if (!is_valid_channel_pair(mode0, mode1)) return -1;
    (void)mode1;
    // slot0: sender, slot1: receiver
    int res = sys_slab_alloc_from_ram(ram_cap, ObjectType::RecvEndpoint, target_cs1, slot1);
    if (res != 0) return res;

    std::uint64_t cs0 = (target_cs0 == 0 || target_cs0 == CAP_SELF_CSPACE || target_cs0 == CPTR_ROOT)
                        ? CPTR_ROOT
                        : to_root_cptr(target_cs0);
    std::uint64_t cs1 = (target_cs1 == 0 || target_cs1 == CAP_SELF_CSPACE || target_cs1 == CPTR_ROOT)
                        ? CPTR_ROOT
                        : to_root_cptr(target_cs1);
    std::uint64_t recv_cptr = (cs1 == CPTR_ROOT) ? to_root_cptr(slot1) : compose_cptr(target_cs1, slot1, 12);
    std::uint64_t dest_cptr = (cs0 == CPTR_ROOT) ? to_root_cptr(slot0) : compose_cptr(target_cs0, slot0, 12);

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
    std::uint32_t send_cptr30 = (send_msg && send_msg->has_cap)
        ? normalize_to_compact30(send_msg->transferred_cap)
        : COMPACT30_CPTR_NULL;
    std::uint32_t recv_cptr30 = (effective_slot != 0)
        ? normalize_to_compact30(effective_slot)
        : COMPACT30_CPTR_NULL;

    bool nonblock = (flags & IPC_FLAG_NONBLOCK) != 0;
    std::uint64_t packed_rax = pack_ipc_rax(send_cptr30, recv_cptr30, Syscall::Call, nonblock);

    std::uint64_t d0 = send_msg ? send_msg->data[0] : 0;
    std::uint64_t d1 = send_msg ? send_msg->data[1] : 0;
    std::uint64_t d2 = send_msg ? send_msg->data[2] : 0;
    std::uint64_t d3 = send_msg ? send_msg->data[3] : 0;
    std::uint64_t d4 = send_msg ? send_msg->data[4] : 0;

    SysInvokeResult res = sys_invoke_ipc(packed_rax, cap_id, d0, d1, d2, d3, d4);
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
    std::uint32_t send_cptr30 = (reply_msg && reply_msg->has_cap)
        ? normalize_to_compact30(reply_msg->transferred_cap)
        : COMPACT30_CPTR_NULL;
    std::uint32_t recv_cptr30 = (effective_slot != 0)
        ? normalize_to_compact30(effective_slot)
        : COMPACT30_CPTR_NULL;

    bool nonblock = (flags & IPC_FLAG_NONBLOCK) != 0;
    Syscall sys_num;
    if (reply_msg != nullptr && recv_msg != nullptr) {
        sys_num = Syscall::ReplyRecv;
    } else if (reply_msg != nullptr) {
        sys_num = Syscall::Reply;
    } else {
        sys_num = Syscall::Recv;
    }

    std::uint64_t packed_rax = pack_ipc_rax(send_cptr30, recv_cptr30, sys_num, nonblock);

    std::uint64_t d0 = reply_msg ? reply_msg->data[0] : 0;
    std::uint64_t d1 = reply_msg ? reply_msg->data[1] : 0;
    std::uint64_t d2 = reply_msg ? reply_msg->data[2] : 0;
    std::uint64_t d3 = reply_msg ? reply_msg->data[3] : 0;
    std::uint64_t d4 = reply_msg ? reply_msg->data[4] : 0;

    SysInvokeResult res = sys_invoke_ipc(packed_rax, ep_cap, d0, d1, d2, d3, d4);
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


PtCacheEntry g_pt_cache[PT_CACHE_SIZE];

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
    return static_cast<int>(sys_invoke(parent_pt_cap, static_cast<std::uint64_t>(PTOp::MapTable), to_root_cptr(child_pt_cap), index));
}

int sys_pagetable_map_frame(std::uint32_t pt_cap, std::uint32_t index, std::uint64_t frame_cap, std::uint64_t flags, std::uint64_t page_offset) {
    if (index >= 512) {
        return -1;
    }
    return static_cast<int>(sys_invoke(pt_cap, static_cast<std::uint64_t>(PTOp::MapFrame), to_root_cptr(frame_cap), index, flags, page_offset));
}

int sys_pt_unmap(std::uint32_t pt_cap, std::uint64_t vaddr_or_index) {
    return static_cast<int>(sys_invoke(pt_cap, static_cast<std::uint64_t>(PTOp::Unmap), vaddr_or_index));
}

int sys_cap_identify(std::uint32_t cap_id, CapInfo* info) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Identify), to_root_cptr(cap_id), reinterpret_cast<std::uint64_t>(info)));
}

std::uint32_t sys_pagetable_alloc(std::uint32_t ram_cap, std::uint32_t level) {
    ObjectType t = (level == 4) ? ObjectType::VSpace : ObjectType::PageTable;
    return sys_ram_retype(ram_cap, t, level);
}

std::uint32_t sys_alloc_shared_pt(std::uint32_t ram_cap, std::size_t num_pages, std::uint64_t flags) {
    (void)flags;
    if (num_pages == 0) return INVALID_CAP_ID;
    return sys_frame_alloc(ram_cap, num_pages);
}

std::uint32_t sys_ensure_intermediate_pt(std::uint32_t vspace_cap, std::uint32_t ram_cap, std::uint64_t virt_addr, std::uint32_t target_level) {
    if (target_level < 1 || target_level > 3) return static_cast<std::uint32_t>(-1);

    std::uint64_t pml4_idx = (virt_addr >> 39) & 0x1FFULL;
    std::uint64_t pdpt_idx = (virt_addr >> 30) & 0x1FFULL;
    std::uint64_t pd_idx   = (virt_addr >> 21) & 0x1FFULL;

    // 1. Level 3 (PDPT)
    std::uint32_t pdpt_cap = cache_lookup(vspace_cap, 3, pml4_idx);
    if (pdpt_cap == 0) {
        pdpt_cap = sys_pagetable_alloc(ram_cap, 3);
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
        pd_cap = sys_pagetable_alloc(ram_cap, 2);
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
        pt_cap = sys_pagetable_alloc(ram_cap, 1);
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
    CapInfo info{};
    int id_res = sys_cap_identify(cap, &info);
    if (id_res != 0) {
        info.type = CAP_TYPE_FRAME;
        info.size = 4096;
    }

    if (info.type == CAP_TYPE_FRAME) {
        std::uint64_t cap_pages = (info.size > 0) ? ((info.size + 4095) / 4096) : 1;
        std::uint64_t req_pages = (size > 0) ? ((size + 4095) / 4096) : cap_pages;
        std::uint64_t num_pages = (req_pages <= cap_pages) ? req_pages : cap_pages;
        for (std::uint64_t p = 0; p < num_pages; ++p) {
            std::uint64_t cur_virt = virt_addr + p * 4096;
            std::uint32_t pt_cap = sys_ensure_intermediate_pt(vspace_cap, ram_cap, cur_virt, 1);
            if (pt_cap == static_cast<std::uint32_t>(-1)) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_vspace_unmap(vspace_cap, virt_addr + r * 4096);
                }
                return -1;
            }
            std::uint16_t pt_idx = static_cast<std::uint16_t>((cur_virt >> 12) & 0x1FFULL);
            int res = sys_pagetable_map_frame(pt_cap, pt_idx, cap, flags, p);
            if (res != 0) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_vspace_unmap(vspace_cap, virt_addr + r * 4096);
                }
                return res;
            }
        }
        return 0;
    } else if (info.type == CAP_TYPE_PAGETABLE) {
        if (info.level == 1) {
            std::uint32_t pd_cap = sys_ensure_intermediate_pt(vspace_cap, ram_cap, virt_addr, 2);
            if (pd_cap == static_cast<std::uint32_t>(-1)) return -1;
            std::uint16_t pd_idx = static_cast<std::uint16_t>((virt_addr >> 21) & 0x1FFULL);
            return sys_pagetable_map(pd_cap, pd_idx, cap);
        } else if (info.level == 2) {
            std::uint32_t pdpt_cap = sys_ensure_intermediate_pt(vspace_cap, ram_cap, virt_addr, 3);
            if (pdpt_cap == static_cast<std::uint32_t>(-1)) return -1;
            std::uint16_t pdpt_idx = static_cast<std::uint16_t>((virt_addr >> 30) & 0x1FFULL);
            return sys_pagetable_map(pdpt_cap, pdpt_idx, cap);
        }
    }
    return -1;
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
    return sys_pt_unmap(pt_cap, virt_addr);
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
    std::uint64_t packed_rax = pack_ipc_rax(0, 0, Syscall::Call, false);
    auto res = sys_invoke_ipc(packed_rax, frame_cap, static_cast<std::uint64_t>(FrameOp::GetPhys));
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

std::uint64_t sys_frame_size(std::uint32_t frame_cap) {
    std::uint64_t packed_rax = pack_ipc_rax(0, 0, Syscall::Call, false);
    auto res = sys_invoke_ipc(packed_rax, frame_cap, static_cast<std::uint64_t>(FrameOp::GetSize));
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

void sys_debug_print(const char* str) {
    if (!str) return;
    sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Write), reinterpret_cast<std::uint64_t>(str));
}

int sys_cap_mint(std::uint32_t target_cspace, std::uint32_t target_slot, std::uint32_t src_cap, std::uint32_t new_rights, std::uint64_t badge, std::uint8_t child_size_bits) {
    bool is_self = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT);
    std::uint64_t dest_cptr = is_self ? to_root_cptr(target_slot) : compose_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Mint), dest_cptr, to_root_cptr(src_cap), new_rights, badge));
}

int sys_cap_revoke(std::uint32_t cap_id) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Revoke), to_root_cptr(cap_id)));
}

int sys_cap_delete(std::uint32_t cap_id) {
    int res = static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Delete), to_root_cptr(cap_id)));
    if (res == 0 && cap_id < CSpaceSlotAllocator::MAX_SLOTS) {
        g_slot_allocator.free(cap_id);
    }
    return res;
}

int sys_cnode_derive(std::uint32_t cnode, std::uint32_t src_cap, std::uint32_t dest_slot, std::uint32_t rights) {
    std::uint64_t cn_cptr = (cnode == 0 || cnode == CAP_SELF_CSPACE || cnode == CPTR_ROOT) ? CPTR_ROOT : to_root_cptr(cnode);
    return static_cast<int>(sys_invoke(cn_cptr, static_cast<std::uint64_t>(CNodeOp::Derive), to_root_cptr(src_cap), to_root_cptr(dest_slot), rights));
}

int sys_cap_derive(std::uint32_t receiver, std::uint32_t parent_cap, std::uint32_t dest_slot, std::uint32_t rights, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(to_root_cptr(receiver), static_cast<std::uint64_t>(GENERIC_OP_DERIVE), to_root_cptr(parent_cap), to_root_cptr(dest_slot), rights, badge));
}

int sys_tcb_configure(std::uint32_t tcb_cap, std::uint32_t cspace_cap,
                      std::uint32_t vspace_cap, std::uint64_t rip,
                      std::uint64_t user_rsp) {
    std::uint64_t cs = (cspace_cap == 0 || cspace_cap == CAP_SELF_CSPACE) ? CPTR_ROOT : to_root_cptr(cspace_cap);
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::Configure), cs, to_root_cptr(vspace_cap), rip, user_rsp));
}

int sys_tcb_set_fault_endpoint(std::uint32_t tcb_cap, std::uint32_t ep_cap) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::SetFaultEp), ep_cap ? to_root_cptr(ep_cap) : 0));
}

int sys_tcb_set_fault_ep(std::uint32_t tcb_cap, std::uint32_t ep_cap) {
    return sys_tcb_set_fault_endpoint(tcb_cap, ep_cap);
}

int sys_tcb_set_sched_notification(std::uint32_t tcb_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::BindSchedNotif), notif_cap ? to_root_cptr(notif_cap) : 0, badge));
}

int sys_tcb_bind_sched_notification(std::uint32_t tcb_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return sys_tcb_set_sched_notification(tcb_cap, notif_cap, badge);
}

int sys_tcb_set_channel_mode(std::uint32_t tcb_cap, std::uint32_t ep_cap, ChannelMode mode) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::SetChannelMode), to_root_cptr(ep_cap), static_cast<std::uint64_t>(mode)));
}

int sys_tcb_bind_channel_notification(std::uint32_t tcb_cap, std::uint32_t ep_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::BindChannelNotif), to_root_cptr(ep_cap), notif_cap ? to_root_cptr(notif_cap) : 0, badge));
}

int sys_tcb_set_ipc_windows(std::uint32_t tcb_cap, std::uint64_t send_cnode_cptr, std::uint64_t recv_cnode_cptr, std::uint32_t flags) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::SetIpcWindows) | flags, send_cnode_cptr, recv_cnode_cptr));
}

int sys_cspace_cap_insert(std::uint32_t cspace_cap, std::uint32_t target_slot,
                          std::uint32_t src_cap, std::uint32_t rights, std::uint8_t child_size_bits) {
    bool is_self = (cspace_cap == 0 || cspace_cap == CAP_SELF_CSPACE || cspace_cap == CPTR_ROOT);
    std::uint64_t dest_cptr = is_self ? to_root_cptr(target_slot) : compose_cptr(cspace_cap, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, to_root_cptr(src_cap), rights));
}

std::uint32_t sys_vspace_create(std::uint32_t ram_cap) {
    return sys_pagetable_alloc(ram_cap, 4);
}

int sys_ioport_create(std::uint32_t parent_ioport_cap, std::uint16_t base_port, std::uint32_t port_count, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t cs = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT)
                       ? CPTR_ROOT
                       : to_root_cptr(target_cspace);
    return static_cast<int>(sys_invoke(parent_ioport_cap, static_cast<std::uint64_t>(IOPortOp::Create), base_port, port_count, cs, target_slot));
}

std::uint64_t sys_ioport_read(std::uint32_t ioport_cap, std::uint16_t port, std::uint32_t width) {
    std::uint64_t packed_rax = pack_ipc_rax(0, 0, Syscall::Call, false);
    auto res = sys_invoke_ipc(packed_rax, ioport_cap, static_cast<std::uint64_t>(IOPortOp::In), port, width);
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

int sys_ioport_write(std::uint32_t ioport_cap, std::uint16_t port, std::uint64_t value, std::uint32_t width) {
    return static_cast<int>(sys_invoke(ioport_cap, static_cast<std::uint64_t>(IOPortOp::Out), port, value, width));
}

int sys_cap_copy(std::uint32_t dest_slot, std::uint32_t src_slot, std::uint32_t rights) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), to_root_cptr(dest_slot), to_root_cptr(src_slot), rights));
}

int sys_notification_signal(std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(notif_cap, static_cast<std::uint64_t>(NotifOp::Signal), badge));
}

int sys_notification_wait(std::uint32_t notif_cap, std::uint64_t* out_badge) {
    std::uint64_t packed_rax = pack_ipc_rax(0, 0, Syscall::Call, false);
    auto res = sys_invoke_ipc(packed_rax, notif_cap, static_cast<std::uint64_t>(NotifOp::Wait));
    if (res.code == 0 && res.rsi == 0) {
        if (out_badge) *out_badge = res.rdx;
        return 0;
    }
    if (out_badge) *out_badge = 0;
    return static_cast<int>(res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi));
}

int sys_channel_bind_notification(std::uint32_t ep_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    if (!notif_cap || notif_cap == INVALID_CAP_ID) {
        return sys_recv_endpoint_unbind_notification(to_root_cptr(ep_cap));
    }
    return sys_recv_endpoint_bind_notification(to_root_cptr(ep_cap), to_root_cptr(notif_cap), badge);
}

int sys_notification_poll(std::uint32_t notif_cap, std::uint64_t* out_badge) {
    std::uint64_t packed_rax = pack_ipc_rax(0, 0, Syscall::Call, false);
    auto res = sys_invoke_ipc(packed_rax, notif_cap, static_cast<std::uint64_t>(NotifOp::Poll));
    if (res.code == 0 && res.rsi == 0) {
        if (out_badge) *out_badge = res.rdx;
        return 0;
    }
    if (out_badge) *out_badge = 0;
    return static_cast<int>(res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi));
}

int sys_notification_bind_parent(std::uint32_t child_notif_cap, std::uint32_t parent_notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(child_notif_cap, static_cast<std::uint64_t>(NotifOp::BindParent), parent_notif_cap ? to_root_cptr(parent_notif_cap) : 0, badge));
}

int sys_notification_unbind_parent(std::uint32_t child_notif_cap) {
    return static_cast<int>(sys_invoke(child_notif_cap, static_cast<std::uint64_t>(NotifOp::UnbindParent)));
}

int sys_tcb_cancel_ipc(std::uint32_t tcb_cap) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::CancelIPC)));
}

int sys_tcb_get_cpu_time(std::uint32_t tcb_cap, std::uint64_t* out_cycles) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::GetCPUTime), reinterpret_cast<std::uint64_t>(out_cycles)));
}

int sys_tcb_bind_baton(std::uint32_t tcb_cap, std::uint32_t baton_cap) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::BindBaton), baton_cap ? to_root_cptr(baton_cap) : 0));
}

int sys_baton_bind_notification(std::uint32_t baton_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(baton_cap, static_cast<std::uint64_t>(BatonOp::BindNotif), notif_cap ? to_root_cptr(notif_cap) : 0, badge));
}

int sys_baton_set_timeout_notification(std::uint32_t baton_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return sys_baton_bind_notification(baton_cap, notif_cap, badge);
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type-c-linkage"
SchedResult sys_baton_switch(std::uint32_t target_baton_cap, std::uint64_t quantum_us) {
    std::uint64_t packed_rax = pack_ipc_rax(0, 0, Syscall::Call, false);
    register std::uint64_t rax __asm__("rax") = packed_rax;
    register std::uint64_t rdi __asm__("rdi") = to_root_cptr(target_baton_cap);
    register std::uint64_t rsi __asm__("rsi") = static_cast<std::uint64_t>(BatonOp::Switch);
    register std::uint64_t rdx __asm__("rdx") = quantum_us;
    register std::uint64_t r10 __asm__("r10") = 0;
    register std::uint64_t r8  __asm__("r8")  = 0;
    register std::uint64_t r9  __asm__("r9")  = 0;

    __asm__ volatile(
        "syscall"
        : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx), "+r"(r10), "+r"(r8), "+r"(r9)
        :
        : "rcx", "r11", "memory"
    );

    SchedResult res;
    if (static_cast<std::int64_t>(rax) < 0) {
        res.reason = static_cast<SchedReason>(rax);
        res.consumed_cycles = 0;
    } else {
        res.reason = static_cast<SchedReason>(rsi);
        res.consumed_cycles = rdx;
    }
    return res;
}

#pragma GCC diagnostic pop

int sys_baton_inject(std::uint32_t target_baton_cap, std::uint64_t budget_us) {
    return static_cast<int>(sys_invoke(target_baton_cap, static_cast<std::uint64_t>(BatonOp::Inject), budget_us));
}

int sys_thread_set_notification(std::uint32_t thread_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return sys_tcb_set_sched_notification(thread_cap, notif_cap, badge);
}

int sys_irq_configure_budget(std::uint32_t irq_handler_cap, std::uint64_t budget_us, std::uint32_t dest_slot) {
    std::uint64_t dest_cptr = (dest_slot != 0 && dest_slot != INVALID_CAP_ID) ? to_root_cptr(dest_slot) : 0;
    return static_cast<int>(sys_invoke(irq_handler_cap, static_cast<std::uint64_t>(IRQOp::ConfigureBudget), budget_us, dest_cptr));
}

int sys_irq_trigger(std::uint32_t irq_handler_cap) {
    return static_cast<int>(sys_invoke(irq_handler_cap, static_cast<std::uint64_t>(IRQOp::Trigger)));
}

int sys_irq_get(std::uint32_t irq_cnode_cap, std::uint8_t vector, std::uint32_t target_cspace, std::uint32_t target_slot) {
    bool is_self = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT);
    std::uint64_t dest_cptr = is_self ? to_root_cptr(target_slot) : compose_cptr(target_cspace, target_slot, 12);
    std::uint64_t src_cptr = compose_cptr(irq_cnode_cap, vector, 8);
    if (dest_cptr == CPTR_NULL || src_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, src_cptr, CapRights::ALL.raw()));
}

int sys_irq_handler_set_notification(std::uint32_t irq_handler_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(irq_handler_cap, static_cast<std::uint64_t>(IRQOp::SetNotification), notif_cap ? to_root_cptr(notif_cap) : 0, badge));
}

int sys_irq_set_notification(std::uint32_t irq_handler_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return sys_irq_handler_set_notification(irq_handler_cap, notif_cap, badge);
}

int sys_tcb_get_id(std::uint32_t tcb_cap, std::uint64_t* out_id) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::GetId), reinterpret_cast<std::uint64_t>(out_id)));
}

} // extern "C"

} // namespace oz
