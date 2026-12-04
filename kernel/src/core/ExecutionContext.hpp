#pragma once
#include <cstdint>
#include <oz/SchedTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include "arch/x86_64/TrapFrame.hpp"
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
    ThreadState state{ThreadState::Unconfigured};
    PhysicalAddress<PageTable> pml4_phys;
    void* user_data{nullptr};
    void (*cleanup)(void*){nullptr};

    TrapFrame trap_frame{};
    std::uint64_t user_fs_base{0};
    std::uint64_t user_gs_base{0};

    Capability root_cslot;

    // Baton Scheduling Context (v2 Independent Capability Model)
    std::uint64_t last_switched_in{0};
    std::uint64_t last_consumed_cycles{0};
    std::uint64_t total_cpu_cycles{0};

    explicit ExecutionContext(std::uint64_t id,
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
};

inline ResolvedSlot resolve_cslot(ExecutionContext* ctx, std::uint64_t packed_cptr) {
    if (!ctx) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_INVALID};
    }
    if (packed_cptr == CPTR_ROOT) {
        return {nullptr, &ctx->root_cslot, CapRights::NONE, 0};
    }
    if (ctx->root_cslot.type() == CapType::CNode) {
        return resolve_cslot(ctx->root_cslot, packed_cptr, CapRights::NONE);
    }
    return {nullptr, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
}

} // namespace oz
