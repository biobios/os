#pragma once
#include <cstdint>
#include <oz/SchedTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include "core/CNode.hpp"
#include "memory/IFrameManager.hpp"
#include "memory/PageTable.hpp"
#include "memory/Address.hpp"

namespace oz {

class Baton;
class Notification;
class Thread;

void unblock_thread_raw(Thread* t);
void unblock_thread(Thread* t);
ExecutionContext* get_current_context();

// Thread context saved on the stack during a context switch.
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wpadded"
struct ThreadContext {
    std::uint64_t r15;
    std::uint64_t r14;
    std::uint64_t r13;
    std::uint64_t r12;
    std::uint64_t rbp;
    std::uint64_t rbx;
    std::uint64_t rip; // Pushed by call instruction
};
#pragma GCC diagnostic pop

enum class ThreadState : std::uint8_t {
    Unconfigured,
    Runnable,
    BlockedOnRecv,
    BlockedOnCall,
    Blocked,
    Dead
};

class ExecutionContext : public PhysicalAddressProvider {
public:
    std::uint64_t id{0};
    void* rsp{nullptr};
    void* stack_base{nullptr};
    std::uint64_t stack_size{0};
    PageBlock<> stack_block{};
    std::uint8_t frame_level{0};

    ThreadState state{ThreadState::Unconfigured};
    PhysicalAddress<PageTable> pml4_phys;
    void* user_data{nullptr};
    void (*cleanup)(void*){nullptr};

    std::uint64_t gs_base{0};
    std::uint64_t kernel_gs_base{0};
    std::uint64_t syscall_user_rsp{0};

    Capability root_cslot;
    std::uint64_t user_rip{0};
    std::uint64_t user_rsp{0};

    // Baton Scheduling Context (v2 Independent Capability Model)
    std::uint64_t last_switched_in{0};
    std::uint64_t last_consumed_cycles{0};
    std::uint64_t total_cpu_cycles{0};
    std::uint64_t preempted_irq_vector{0};
    SchedReason sched_reason{SchedReason::NONE};

    Notification* exit_notif{nullptr};
    std::uint64_t exit_badge{0};

    ExecutionContext(std::uint64_t id, void* stack, std::uint64_t size, PageBlock<> block, std::uint8_t level,
                    PhysicalAddress<PageTable> pml4_phys = PhysicalAddressProvider::nullPhysicalAddress<PageTable>());
    virtual ~ExecutionContext();

    virtual bool isInterruptThread() const { return false; }

    virtual Baton* get_active_baton() const { return nullptr; }
    bool has_baton() const { return get_active_baton() != nullptr; }

    bool is_dead() const {
        return state == ThreadState::Dead;
    }

    bool is_blocked() const {
        return state == ThreadState::Blocked ||
               state == ThreadState::BlockedOnRecv ||
               state == ThreadState::BlockedOnCall;
    }

    bool is_ipc_blocked() const {
        return state == ThreadState::BlockedOnRecv ||
               state == ThreadState::BlockedOnCall;
    }

    void setSyscallReturnValue(SchedReason reason) {
        sched_reason = reason;
    }
};

inline ResolvedSlot resolve_cslot(ExecutionContext* ctx, std::uint64_t packed_cptr) {
    if (!ctx) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_INVALID};
    }
    // CPTR_ROOT (0x1) の解決: スレッドの root_cslot を直接返す
    if (packed_cptr == CPTR_ROOT) {
        return {nullptr, &ctx->root_cslot, CapRights::ALL, 0};
    }
    // root_cslot が CNodeCap の場合、CNode 木構造を走査
    if (ctx->root_cslot.type() == CapType::CNode) {
        return resolve_cslot(ctx->root_cslot, packed_cptr);
    }
    // root_cslot が未設定または CNode 以外で下位スロットを探索しようとした場合はエラー
    return {nullptr, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
}

} // namespace oz
