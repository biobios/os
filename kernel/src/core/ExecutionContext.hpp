#pragma once
#include <cstdint>
#include <oz/SchedTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include "core/CNode.hpp"
#include "memory/IFrameManager.hpp"
#include "memory/PageTable.hpp"
#include "memory/Address.hpp"

namespace oz {

class CSpace;
class Baton;
class Notification;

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

enum class ThreadState {
    Ready,
    Running,
    Blocked,
    BlockedOnRecv,
    BlockedOnSend,
    BlockedOnCall,
    BlockedOnReply,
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

    ThreadState state{ThreadState::Ready};
    PhysicalAddress<PageTable> pml4_phys;
    void* user_data{nullptr};
    void (*cleanup)(void*){nullptr};

    std::uint64_t gs_base{0};
    std::uint64_t kernel_gs_base{0};
    std::uint64_t syscall_user_rsp{0};

    bool is_untyped_backed{false};
    CSpace* cspace{nullptr};
    Capability root_cslot;
    std::uint64_t user_rip{0};
    std::uint64_t user_rsp{0};

    // Baton Scheduling Context (v2 Independent Capability Model)
    Baton* baton{nullptr};
    bool is_blocked{false};
    bool is_dead{false};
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

    bool has_baton() const;
    bool is_runnable() const {
        return state == ThreadState::Ready && has_baton();
    }

    void setSyscallReturnValue(SchedReason reason) {
        sched_reason = reason;
    }
};

inline ResolvedSlot resolve_cslot(ExecutionContext* ctx, std::uint64_t packed_cptr) {
    if (!ctx) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_INVALID};
    }
    if (packed_cptr == CPTR_ROOT) {
        if (!ctx->root_cslot.is_null()) {
            return {nullptr, &ctx->root_cslot, CapRights::ALL, 0};
        }
        if (ctx->cspace) {
            Capability* slot = ctx->cspace->getSlot(CAP_SELF_CSPACE);
            if (slot && !slot->is_null()) {
                return {nullptr, slot, CapRights::ALL, 0};
            }
        }
        return {nullptr, &ctx->root_cslot, CapRights::ALL, 0};
    }
    if (ctx->root_cslot.type() == CapType::CNode) {
        auto res = resolve_cslot(ctx->root_cslot, packed_cptr);
        if (res.error == 0) {
            return res;
        }
        if (ctx->cspace && packed_cptr < CSpace::MAX_CAPS) {
            Capability* slot = ctx->cspace->getSlot(static_cast<CapID>(packed_cptr));
            if (slot) {
                return {nullptr, slot, CapRights::ALL, 0};
            }
        }
        return res;
    }
    if (ctx->cspace && packed_cptr < CSpace::MAX_CAPS) {
        Capability* slot = ctx->cspace->getSlot(static_cast<CapID>(packed_cptr));
        if (slot) {
            return {nullptr, slot, CapRights::ALL, 0};
        }
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
    }
    return {nullptr, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
}

} // namespace oz
