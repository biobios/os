#include "syscall.hpp"

namespace oz {

SysInvokeResult sys_invoke_ipc(std::uint64_t packed_rax, std::uint64_t ep_cptr, std::uint64_t op_and_flags,
                               std::uint64_t data0, std::uint64_t data1,
                               std::uint64_t data2, std::uint64_t data3) {
    if (ep_cptr != 0 && ep_cptr != CPTR_ROOT) {
        ep_cptr = to_root_cptr(ep_cptr);
    }
    SysInvokeResult res{};
    register std::uint64_t r_rax __asm__("rax") = packed_rax;
    register std::uint64_t r_rdi __asm__("rdi") = ep_cptr;
    register std::uint64_t r_rsi __asm__("rsi") = op_and_flags;
    register std::uint64_t r_rdx __asm__("rdx") = data0;
    register std::uint64_t r_r10 __asm__("r10") = data1;
    register std::uint64_t r_r8  __asm__("r8")  = data2;
    register std::uint64_t r_r9  __asm__("r9")  = data3;

    __asm__ volatile (
        "syscall"
        : "+a"(r_rax), "+S"(r_rsi), "+d"(r_rdx), "+r"(r_r10), "+r"(r_r8), "+r"(r_r9)
        : "D"(r_rdi)
        : "rcx", "r11", "memory"
    );

    res.code = static_cast<std::int64_t>(r_rax);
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
    receiver_cptr = to_root_cptr(receiver_cptr);
    register std::uint64_t r_rax __asm__("rax") = static_cast<std::uint64_t>(Syscall::Invoke);
    register std::uint64_t r_rdi __asm__("rdi") = receiver_cptr;
    register std::uint64_t r_rsi __asm__("rsi") = op_and_flags;
    register std::uint64_t r_rdx __asm__("rdx") = arg1;
    register std::uint64_t r_r10 __asm__("r10") = arg2;
    register std::uint64_t r_r8  __asm__("r8")  = arg3;
    register std::uint64_t r_r9  __asm__("r9")  = arg4;

    __asm__ volatile (
        "syscall"
        : "+a"(r_rax), "+d"(r_rdx)
        : "r"(r_rdi), "r"(r_rsi), "r"(r_r10), "r"(r_r8), "r"(r_r9)
        : "rcx", "r11", "memory"
    );
    return static_cast<std::int64_t>(r_rax);
}

void sys_exit(int status) {
    syscall(Syscall::Exit, static_cast<std::uint64_t>(status), 0, 0, 0, 0, 0);
    while (1) {
        __asm__ volatile("pause");
    }
}

int sys_yield() {
    return static_cast<int>(syscall(Syscall::Yield, 0, 0, 0, 0, 0, 0));
}

int sys_untyped_retype_bulk(std::uint32_t untyped_cap, ObjectType target_type, std::uint64_t size_or_arg, std::uint32_t target_cspace, std::uint32_t start_slot, std::size_t count) {
    std::uint64_t cs = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT)
                       ? CPTR_ROOT
                       : to_root_cptr(target_cspace);
    std::uint64_t dest = (cs << 32) | static_cast<std::uint32_t>(start_slot);
    return static_cast<int>(sys_invoke(untyped_cap, static_cast<std::uint64_t>(UntypedOp::RetypeBulk), static_cast<std::uint64_t>(target_type), size_or_arg, dest, count));
}

int sys_channel_create(std::uint32_t untyped_cap,
                       std::uint32_t target_cs0, std::uint32_t slot0,
                       std::uint32_t target_cs1, std::uint32_t slot1,
                       ChannelMode mode0, ChannelMode mode1) {
    std::uint64_t cs0 = (target_cs0 == 0 || target_cs0 == CAP_SELF_CSPACE || target_cs0 == CPTR_ROOT)
                        ? CPTR_ROOT
                        : to_root_cptr(target_cs0);
    std::uint64_t cs1 = (target_cs1 == 0 || target_cs1 == CAP_SELF_CSPACE || target_cs1 == CPTR_ROOT)
                        ? CPTR_ROOT
                        : to_root_cptr(target_cs1);
    std::uint64_t cs0_slot0 = (cs0 << 32) | static_cast<std::uint32_t>(slot0);
    std::uint64_t cs1_slot1 = (cs1 << 32) | static_cast<std::uint32_t>(slot1);
    std::uint64_t modes = static_cast<std::uint32_t>(mode0) | (static_cast<std::uint64_t>(mode1) << 32);
    return static_cast<int>(sys_invoke(untyped_cap, static_cast<std::uint64_t>(UntypedOp::CreateChannel), cs0_slot0, cs1_slot1, modes));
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
    std::uint16_t send_cptr16 = (send_msg && send_msg->has_cap && send_msg->transferred_cap != 0)
        ? encode_compact_cptr(static_cast<std::uint16_t>(send_msg->transferred_cap), 12)
        : 0;
    std::uint16_t recv_cptr16 = (effective_slot != 0)
        ? encode_compact_cptr(static_cast<std::uint16_t>(effective_slot), 12)
        : 0;

    std::uint64_t packed_rax = pack_ipc_rax(send_cptr16, recv_cptr16, static_cast<std::uint64_t>(Syscall::Invoke));
    std::uint64_t op_and_flags = pack_ipc_rsi(EndpointOp::Call, (flags & IPC_FLAG_BLOCK) ? IPC_INVOKE_FLAG_BLOCK : 0);

    std::uint64_t d0 = send_msg ? send_msg->data[0] : 0;
    std::uint64_t d1 = send_msg ? send_msg->data[1] : 0;
    std::uint64_t d2 = send_msg ? send_msg->data[2] : 0;
    std::uint64_t d3 = send_msg ? send_msg->data[3] : 0;

    SysInvokeResult res = sys_invoke_ipc(packed_rax, cap_id, op_and_flags, d0, d1, d2, d3);
    if (res.code == 0) {
        if (recv_msg) {
            recv_msg->data[0] = res.rdx;
            recv_msg->data[1] = res.r10;
            recv_msg->data[2] = res.r8;
            recv_msg->data[3] = res.r9;
            recv_msg->badge = (res.rsi >> IPC_BADGE_SHIFT);
            recv_msg->has_cap = (res.rsi & IPC_FLAG_ATTACH_CAP) != 0;
            recv_msg->transferred_cap = recv_msg->has_cap ? effective_slot : 0;
        }
        return 0;
    }
    return static_cast<int>(res.code);
}

int sys_reply_and_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t flags, std::uint32_t recv_slot) {
    std::uint32_t effective_slot = (recv_slot == IPC_RECV_SLOT_NONE) ? 0 : recv_slot;
    std::uint16_t send_cptr16 = (reply_msg && reply_msg->has_cap && reply_msg->transferred_cap != 0)
        ? encode_compact_cptr(static_cast<std::uint16_t>(reply_msg->transferred_cap), 12)
        : 0;
    std::uint16_t recv_cptr16 = (effective_slot != 0)
        ? encode_compact_cptr(static_cast<std::uint16_t>(effective_slot), 12)
        : 0;

    std::uint64_t packed_rax = pack_ipc_rax(send_cptr16, recv_cptr16, static_cast<std::uint64_t>(Syscall::Invoke));

    EndpointOp op;
    if (reply_msg != nullptr && recv_msg != nullptr) {
        op = EndpointOp::ReplyRecv;
    } else if (reply_msg != nullptr) {
        op = EndpointOp::Reply;
    } else {
        op = EndpointOp::Recv;
    }

    std::uint64_t op_and_flags = pack_ipc_rsi(op, (flags & IPC_FLAG_BLOCK) ? IPC_INVOKE_FLAG_BLOCK : 0);

    std::uint64_t d0 = reply_msg ? reply_msg->data[0] : 0;
    std::uint64_t d1 = reply_msg ? reply_msg->data[1] : 0;
    std::uint64_t d2 = reply_msg ? reply_msg->data[2] : 0;
    std::uint64_t d3 = reply_msg ? reply_msg->data[3] : 0;

    SysInvokeResult res = sys_invoke_ipc(packed_rax, ep_cap, op_and_flags, d0, d1, d2, d3);
    if (res.code == 0) {
        if (recv_msg) {
            recv_msg->data[0] = res.rdx;
            recv_msg->data[1] = res.r10;
            recv_msg->data[2] = res.r8;
            recv_msg->data[3] = res.r9;
            recv_msg->badge = (res.rsi >> IPC_BADGE_SHIFT);
            recv_msg->has_cap = (res.rsi & IPC_FLAG_ATTACH_CAP) != 0;
            recv_msg->transferred_cap = recv_msg->has_cap ? effective_slot : 0;
        }
        return 0;
    }
    return static_cast<int>(res.code);
}

int sys_reply_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t recv_slot) {
    return sys_reply_and_recv(ep_cap, reply_msg, recv_msg, IPC_FLAG_BLOCK, recv_slot);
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

int sys_pagetable_create(std::uint32_t untyped_cap, std::uint32_t frame_cap, std::uint32_t level, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t cs = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT)
                       ? CPTR_ROOT
                       : to_root_cptr(target_cspace);
    return static_cast<int>(sys_invoke(untyped_cap, static_cast<std::uint64_t>(UntypedOp::CreatePageTable), to_root_cptr(frame_cap), level, cs, target_slot));
}

int sys_pagetable_map(std::uint32_t parent_pt_cap, std::uint32_t index, std::uint32_t child_pt_cap) {
    if (index >= 512) {
        return -1;
    }
    return static_cast<int>(sys_invoke(parent_pt_cap, static_cast<std::uint64_t>(PTOp::MapChild), to_root_cptr(child_pt_cap), index));
}

int sys_pagetable_map_frame(std::uint32_t pt_cap, std::uint32_t index, std::uint32_t frame_cap, std::uint64_t flags) {
    if (index >= 512) {
        return -1;
    }
    return static_cast<int>(sys_invoke(pt_cap, static_cast<std::uint64_t>(PTOp::MapFrame), to_root_cptr(frame_cap), index, flags));
}

int sys_cap_unmap(std::uint32_t mapped_cap) {
    return static_cast<int>(sys_invoke(CAP_SELF_VSPACE, static_cast<std::uint64_t>(PTOp::Unmap), to_root_cptr(mapped_cap)));
}

int sys_cap_identify(std::uint32_t cap_id, CapInfo* info) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Identify), to_root_cptr(cap_id), reinterpret_cast<std::uint64_t>(info)));
}

std::uint32_t sys_pagetable_alloc(std::uint32_t untyped_cap, std::uint32_t level) {
    std::uint32_t frame_cap = sys_untyped_retype(untyped_cap, static_cast<std::uint32_t>(ObjectType::Frame), 4096);
    if (frame_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);
    std::uint32_t pt_cap = sys_pagetable_create(untyped_cap, frame_cap, level);
    if (pt_cap == static_cast<std::uint32_t>(-1)) {
        sys_cap_delete(frame_cap);
        return static_cast<std::uint32_t>(-1);
    }
    return pt_cap;
}

std::uint32_t sys_alloc_shared_pt(std::uint32_t untyped_cap, std::size_t num_pages, std::uint64_t flags) {
    if (num_pages == 0 || num_pages > 512) return static_cast<std::uint32_t>(-1);
    std::uint32_t pt_cap = sys_pagetable_alloc(untyped_cap, 1);
    if (pt_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);

    std::uint32_t start_frame = sys_frame_alloc(untyped_cap, 0, num_pages);
    if (start_frame == static_cast<std::uint32_t>(-1)) {
        sys_cap_delete(pt_cap);
        return static_cast<std::uint32_t>(-1);
    }

    for (std::size_t i = 0; i < num_pages; ++i) {
        int res = sys_pagetable_map_frame(pt_cap, static_cast<std::uint32_t>(i), start_frame + i, flags);
        if (res != 0) {
            for (std::size_t j = 0; j < i; ++j) {
                sys_cap_unmap(start_frame + j);
            }
            for (std::size_t j = 0; j < num_pages; ++j) {
                sys_cap_delete(start_frame + j);
            }
            sys_cap_delete(pt_cap);
            return static_cast<std::uint32_t>(-1);
        }
    }
    return pt_cap;
}

std::uint32_t sys_ensure_intermediate_pt(std::uint32_t vspace_cap, std::uint32_t untyped_cap, std::uint64_t virt_addr, std::uint32_t target_level) {
    if (target_level < 1 || target_level > 3) return static_cast<std::uint32_t>(-1);

    std::uint64_t pml4_idx = (virt_addr >> 39) & 0x1FFULL;
    std::uint64_t pdpt_idx = (virt_addr >> 30) & 0x1FFULL;
    std::uint64_t pd_idx   = (virt_addr >> 21) & 0x1FFULL;

    // 1. Level 3 (PDPT)
    std::uint32_t pdpt_cap = cache_lookup(vspace_cap, 3, pml4_idx);
    if (pdpt_cap == 0) {
        pdpt_cap = sys_pagetable_alloc(untyped_cap, 3);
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
        pd_cap = sys_pagetable_alloc(untyped_cap, 2);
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
        pt_cap = sys_pagetable_alloc(untyped_cap, 1);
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


int sys_vspace_ensure_pagetables_range(std::uint32_t vspace_cap, std::uint32_t untyped_cap,
                                       std::uint64_t start_vaddr, std::uint64_t size) {
    std::uint64_t end_vaddr = start_vaddr + size;
    std::uint64_t cur = start_vaddr & ~0xFFFULL;
    while (cur < end_vaddr) {
        if (sys_ensure_intermediate_pt(vspace_cap, untyped_cap, cur, 1) == static_cast<std::uint32_t>(-1)) {
            return -1;
        }
        cur += 0x200000ULL;
    }
    return 0;
}

int sys_vspace_map_with_pagetables(std::uint32_t vspace_cap, std::uint32_t untyped_cap,
                                   std::uint32_t cap, std::uint64_t virt_addr,
                                   std::uint64_t flags, std::uint64_t size) {
    CapInfo info{};
    int id_res = sys_cap_identify(cap, &info);
    if (id_res != 0) {
        info.type = CAP_TYPE_FRAME; // Fallback: Frame
    }

    if (info.type == CAP_TYPE_FRAME) {
        std::uint64_t num_pages = (size > 0) ? ((size + 4095) / 4096) : 1;
        for (std::uint64_t p = 0; p < num_pages; ++p) {
            std::uint64_t cur_virt = virt_addr + p * 4096;
            std::uint32_t cur_cap = cap + static_cast<std::uint32_t>(p);
            std::uint32_t pt_cap = sys_ensure_intermediate_pt(vspace_cap, untyped_cap, cur_virt, 1);
            if (pt_cap == static_cast<std::uint32_t>(-1)) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_cap_unmap(cap + static_cast<std::uint32_t>(r));
                }
                return -1;
            }
            std::uint16_t pt_idx = static_cast<std::uint16_t>((cur_virt >> 12) & 0x1FFULL);
            int res = sys_pagetable_map_frame(pt_cap, pt_idx, cur_cap, flags);
            if (res != 0) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_cap_unmap(cap + static_cast<std::uint32_t>(r));
                }
                return res;
            }
        }
        return 0;
    } else if (info.type == CAP_TYPE_PAGETABLE) {
        if (info.level == 1) {
            std::uint32_t pd_cap = sys_ensure_intermediate_pt(vspace_cap, untyped_cap, virt_addr, 2);
            if (pd_cap == static_cast<std::uint32_t>(-1)) return -1;
            std::uint16_t pd_idx = static_cast<std::uint16_t>((virt_addr >> 21) & 0x1FFULL);
            return sys_pagetable_map(pd_cap, pd_idx, cap);
        } else if (info.level == 2) {
            std::uint32_t pdpt_cap = sys_ensure_intermediate_pt(vspace_cap, untyped_cap, virt_addr, 3);
            if (pdpt_cap == static_cast<std::uint32_t>(-1)) return -1;
            std::uint16_t pdpt_idx = static_cast<std::uint16_t>((virt_addr >> 30) & 0x1FFULL);
            return sys_pagetable_map(pdpt_cap, pdpt_idx, cap);
        }
    }
    return -1;
}

int sys_vspace_map(std::uint32_t vspace_cap, std::uint32_t frame_cap,
                   std::uint64_t virt_addr, std::uint64_t flags) {
    return sys_vspace_map_with_pagetables(vspace_cap, CAP_UNTYPED, frame_cap, virt_addr, flags, 4096);
}

int sys_vspace_unmap(std::uint32_t vspace_cap, std::uint64_t virt_addr_or_cap) {
    (void)vspace_cap;
    if (virt_addr_or_cap >= 4096) return -1;
    return sys_cap_unmap(static_cast<std::uint32_t>(virt_addr_or_cap));
}

std::uint64_t sys_frame_phys_addr(std::uint32_t frame_cap) {
    return static_cast<std::uint64_t>(sys_invoke(frame_cap, static_cast<std::uint64_t>(FrameOp::GetPhys)));
}

std::uint64_t sys_frame_size(std::uint32_t frame_cap) {
    return static_cast<std::uint64_t>(sys_invoke(frame_cap, static_cast<std::uint64_t>(FrameOp::GetSize)));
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

int sys_tcb_configure(std::uint32_t tcb_cap, std::uint32_t cspace_cap,
                      std::uint32_t vspace_cap, std::uint64_t rip,
                      std::uint64_t user_rsp) {
    std::uint64_t cs = (cspace_cap == 0 || cspace_cap == CAP_SELF_CSPACE) ? CPTR_ROOT : to_root_cptr(cspace_cap);
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::Configure), cs, to_root_cptr(vspace_cap), rip, user_rsp));
}

int sys_tcb_resume(std::uint32_t tcb_cap) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::Resume)));
}

int sys_tcb_suspend(std::uint32_t tcb_cap) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::Suspend)));
}

int sys_tcb_set_fault_endpoint(std::uint32_t tcb_cap, std::uint32_t ep_cap) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::SetFaultEp), ep_cap ? to_root_cptr(ep_cap) : 0));
}

int sys_tcb_set_fault_ep(std::uint32_t tcb_cap, std::uint32_t ep_cap) {
    return sys_tcb_set_fault_endpoint(tcb_cap, ep_cap);
}

int sys_tcb_set_exit_notification(std::uint32_t tcb_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(tcb_cap, static_cast<std::uint64_t>(TCBOp::BindExitNotif), notif_cap ? to_root_cptr(notif_cap) : 0, badge));
}

int sys_tcb_bind_exit_notification(std::uint32_t tcb_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return sys_tcb_set_exit_notification(tcb_cap, notif_cap, badge);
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

std::uint32_t sys_vspace_create(std::uint32_t untyped_cap) {
    return sys_pagetable_alloc(untyped_cap, 4);
}

int sys_irq_handler_create(std::uint32_t untyped_cap, std::uint8_t vector, std::uint32_t notification_ep_cap, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t cs = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT)
                       ? CPTR_ROOT
                       : to_root_cptr(target_cspace);
    std::uint64_t notif_cptr = (notification_ep_cap != 0 && notification_ep_cap != INVALID_CAP_ID) ? to_root_cptr(notification_ep_cap) : notification_ep_cap;
    return static_cast<int>(sys_invoke(untyped_cap, static_cast<std::uint64_t>(UntypedOp::CreateIRQHandler), vector, notif_cptr, cs, target_slot));
}

int sys_irq_ack(std::uint32_t irq_handler_cap) {
    return static_cast<int>(sys_invoke(irq_handler_cap, static_cast<std::uint64_t>(IRQOp::Ack)));
}

int sys_irq_acknowledge(std::uint32_t irq_handler_cap) {
    return sys_irq_ack(irq_handler_cap);
}

int sys_ioport_create(std::uint32_t parent_ioport_cap, std::uint16_t base_port, std::uint32_t port_count, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t cs = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT)
                       ? CPTR_ROOT
                       : to_root_cptr(target_cspace);
    return static_cast<int>(sys_invoke(parent_ioport_cap, static_cast<std::uint64_t>(IOPortOp::Create), base_port, port_count, cs, target_slot));
}

std::uint64_t sys_ioport_read(std::uint32_t ioport_cap, std::uint16_t port, std::uint32_t width) {
    return static_cast<std::uint64_t>(sys_invoke(ioport_cap, static_cast<std::uint64_t>(IOPortOp::In), port, width));
}

int sys_ioport_write(std::uint32_t ioport_cap, std::uint16_t port, std::uint64_t value, std::uint32_t width) {
    return static_cast<int>(sys_invoke(ioport_cap, static_cast<std::uint64_t>(IOPortOp::Out), port, value, width));
}

int sys_untyped_revoke(std::uint32_t untyped_cap) {
    return static_cast<int>(sys_invoke(untyped_cap, static_cast<std::uint64_t>(UntypedOp::Revoke)));
}

int sys_cap_move(std::uint32_t dest_slot, std::uint32_t src_slot) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Move), to_root_cptr(dest_slot), to_root_cptr(src_slot)));
}

int sys_cspace_cap_move(std::uint32_t target_cspace_cap, std::uint32_t target_slot, std::uint32_t src_slot, std::uint8_t child_size_bits) {
    bool is_self = (target_cspace_cap == 0 || target_cspace_cap == CAP_SELF_CSPACE || target_cspace_cap == CPTR_ROOT);
    std::uint64_t dest_cptr = is_self ? to_root_cptr(target_slot) : compose_cptr(target_cspace_cap, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Move), dest_cptr, to_root_cptr(src_slot)));
}

int sys_cap_copy(std::uint32_t dest_slot, std::uint32_t src_slot, std::uint32_t rights) {
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), to_root_cptr(dest_slot), to_root_cptr(src_slot), rights));
}

int sys_notification_signal(std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(notif_cap, static_cast<std::uint64_t>(NotifOp::Signal), badge));
}

int sys_notification_wait(std::uint32_t notif_cap, std::uint64_t* out_badge) {
    auto res = sys_invoke_ipc(static_cast<std::uint64_t>(Syscall::Invoke), notif_cap, static_cast<std::uint64_t>(NotifOp::Wait));
    if (res.code == 0 && out_badge) {
        *out_badge = res.rdx;
    } else if (out_badge) {
        *out_badge = 0;
    }
    return static_cast<int>(res.code);
}

int sys_channel_bind_notification(std::uint32_t ep_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return static_cast<int>(sys_invoke(ep_cap, static_cast<std::uint64_t>(EndpointOp::BindNotification), notif_cap ? to_root_cptr(notif_cap) : 0, badge));
}

int sys_notification_poll(std::uint32_t notif_cap, std::uint64_t* out_badge) {
    auto res = sys_invoke_ipc(static_cast<std::uint64_t>(Syscall::Invoke), notif_cap, static_cast<std::uint64_t>(NotifOp::Poll));
    if (res.code == 0 && out_badge) {
        *out_badge = res.rdx;
    } else if (out_badge) {
        *out_badge = 0;
    }
    return static_cast<int>(res.code);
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
    register std::uint64_t rax __asm__("rax") = static_cast<std::uint64_t>(Syscall::Invoke);
    register std::uint64_t rdi __asm__("rdi") = to_root_cptr(target_baton_cap);
    register std::uint64_t rsi __asm__("rsi") = static_cast<std::uint64_t>(BatonOp::Switch);
    register std::uint64_t rdx __asm__("rdx") = quantum_us;
    register std::uint64_t r10 __asm__("r10") = 0;
    register std::uint64_t r8  __asm__("r8")  = 0;
    register std::uint64_t r9  __asm__("r9")  = 0;

    __asm__ volatile(
        "syscall"
        : "+a"(rax), "+d"(rdx)
        : "r"(rdi), "r"(rsi), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory"
    );

    SchedResult res;
    res.reason = static_cast<SchedReason>(rax);
    res.consumed_cycles = rdx;
    return res;
}

#pragma GCC diagnostic pop

int sys_baton_inject(std::uint32_t target_baton_cap, std::uint64_t budget_us) {
    return static_cast<int>(sys_invoke(target_baton_cap, static_cast<std::uint64_t>(BatonOp::Inject), budget_us));
}

int sys_baton_set_budget(std::uint32_t baton_cap, std::uint64_t budget_us) {
    return static_cast<int>(sys_invoke(baton_cap, static_cast<std::uint64_t>(BatonOp::SetBudget), budget_us));
}

int sys_baton_create_irq(std::uint32_t irq_control_cap, std::uint32_t untyped_cap, std::uint64_t initial_budget_us, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t cs = (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE || target_cspace == CPTR_ROOT)
                       ? CPTR_ROOT
                       : to_root_cptr(target_cspace);
    return static_cast<int>(sys_invoke(untyped_cap, static_cast<std::uint64_t>(UntypedOp::CreateIRQBaton), to_root_cptr(irq_control_cap), initial_budget_us, cs, target_slot));
}

int sys_thread_set_notification(std::uint32_t thread_cap, std::uint32_t notif_cap, std::uint64_t badge) {
    return sys_tcb_set_sched_notification(thread_cap, notif_cap, badge);
}

int sys_irq_wait(std::uint32_t irq_handler_cap, std::uint32_t irq_baton_cap) {
    return static_cast<int>(sys_invoke(irq_handler_cap, static_cast<std::uint64_t>(IRQOp::Wait), irq_baton_cap ? to_root_cptr(irq_baton_cap) : 0));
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
