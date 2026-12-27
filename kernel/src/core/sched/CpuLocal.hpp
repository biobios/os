#pragma once
#include <atomic>
#include <cstdint>
#include <cstddef>
#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "core/cap/Cdt.hpp"
#include "core/sched/SchedDomain.hpp"
#include "core/sched/SchedNode.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "utils/Lockdep.hpp"
#include "utils/Spinlock.hpp"

namespace oz {

class PageTableObject;
class SchedNode;
class Thread;

inline constexpr std::size_t KERNEL_STACK_SIZE     = 16384; // 16 KiB single per-CPU kernel stack
inline constexpr std::size_t DF_IST_STACK_SIZE     = 4096;  //  4 KiB #DF IST1 stack
inline constexpr std::size_t NMI_IST_STACK_SIZE    = 4096;  //  4 KiB NMI IST2 stack
inline constexpr std::size_t MC_IST_STACK_SIZE     = 4096;  //  4 KiB #MC IST3 stack
inline constexpr std::size_t IPI_TLB_INV_BATCH_MAX = 16;

enum class IpiKind : std::uint8_t {
    None            = 0,
    TlbInvPage      = 1,
    TlbFlushContext = 2,
    TlbFlushAll     = 3,
    TlbEvictContext = 4,
};

struct alignas(64) IpiRequest {
    IpiKind                         kind{IpiKind::None};
    std::uint8_t                    va_count{0};
    [[maybe_unused]] std::uint16_t  pad0_{0};
    [[maybe_unused]] std::uint32_t  pad1_{0};
    PhysFrame                       target_pml4{};
    std::uintptr_t                  vas[IPI_TLB_INV_BATCH_MAX]{};
    std::atomic<std::uint64_t>      ack_mask{0};
};
static_assert(sizeof(IpiRequest) % 64 == 0, "IpiRequest must be cache-line aligned");

struct DispatchDecision {
    Thread* next{nullptr}; // nullptr -> enter_idle_loop()
};

struct PerCpuSchedState {
    SchedDomain      base_domain{};
    SchedDomain*     current_domain{nullptr};
    DispatchDecision pending_destruction_decision{};

    void reset(std::uint32_t owner_cpu = 0) {
        base_domain = SchedDomain{};
        base_domain.owner_cpu_id = owner_cpu;
        current_domain = &base_domain;
        pending_destruction_decision = {};
    }
};

struct PerCpuDrainState {
    static constexpr std::size_t PENDING_REVOKE_OBJ_CAP = 64;

    CdtRoot       revoke_root{};
    ObjectHeader* dead_head{nullptr};
    ObjectHeader* dead_tail{nullptr};
    ObjectHeader* pending_revoke_objs[PENDING_REVOKE_OBJ_CAP]{};
    std::size_t   pending_revoke_head{0};
    std::size_t   pending_revoke_count{0};
    bool          in_drain{false};

    void reset() {
        revoke_root.set_first_child(nullptr);
        dead_head = nullptr;
        dead_tail = nullptr;
        for (std::size_t i = 0; i < PENDING_REVOKE_OBJ_CAP; ++i) {
            pending_revoke_objs[i] = nullptr;
        }
        pending_revoke_head = 0;
        pending_revoke_count = 0;
        in_drain  = false;
    }
};

struct alignas(64) CpuLocal {
    // Fixed assembly ABI header (TrapEntry.S / read_cpu_local_ptr): offsets 0..39 MUST NOT move.
    std::uint64_t                  scratch_user_rsp{0};       // offset  0: syscall_entry temporary scratch
    std::uint64_t                  kernel_stack_top{0};       // offset  8: single kernel stack top (16-byte aligned)
    std::uint64_t                  current_trap_frame_end{0}; // offset 16: &current_thread->trap_frame + 1
    Thread*                        current_thread{nullptr};   // offset 24: currently executing thread (nullptr when idle)
    CpuLocal*                      self{nullptr};             // offset 32: self pointer for get_cpu_local()

    // Per-CPU MMU / IPI / execution-ownership metadata
    std::uint64_t                  kernel_cr3{0};             // offset 40: cached physical address of getMasterPML4()
    PageTableObject*               active_vspace{nullptr};    // offset 48: currently loaded L4 PageTableObject (nullptr = kernel)
    std::atomic<std::uint64_t>     pending_ipi_senders{0};    // offset 56: bitmask of CPUs with pending tx_ipi_req
    IpiRequest                     tx_ipi_req{};              // offset 64: outgoing sync TLB shootdown request (own cache lines)
    Spinlock<LockClass::ExecLock>  exec_lock{"cpu_exec_lock"}; // Rank 0
#ifndef OZ_LOCKDEP
    [[maybe_unused]] std::uint8_t  pad0_[7]{0};               // pad 1B Spinlock to 8B boundary
#endif
    PerCpuSchedState               sched{};                   // per-CPU scheduler execution state
    PerCpuDrainState               drain{};                   // per-CPU destruction drain queue & revoke_root
    SchedNode*                     virtual_base_sched{nullptr}; // Infinite virtual root for BaseDomain (Issue 0143)
    BoundCpuBaseSchedSlot          base_sched_cslot{};        // CDT-participating bound BaseDomain root SchedNode
    SchedNode*                     bound_base_sched{nullptr}; // Active BaseDomain root SchedNode (protected by exec_lock)
#ifdef OZ_LOCKDEP
    LockdepState                   lockdep{};                 // per-CPU lock-order verification stack
#endif
#ifdef OZ_DEBUG
    std::uintptr_t                 test_pf_resume_rip{0};     // kernel #PF probe recovery target (0 = disabled)
    std::uint64_t                  smp_test_last_gen{0};      // last executed SMP test worker generation
#endif
    std::uint32_t                  cpu_id{0};                 // logical CPU index (0..MAX_CPUS-1)
    std::atomic<std::uint32_t>     stop_requested{0};         // remote exec_lock stop request counter
    std::uint8_t                   lapic_id{0};               // hardware LAPIC ID
    std::atomic<std::uint8_t>      in_user_or_idle{0};        // 1 while running CPL=3 or entering/in hlt
    bool                           in_idle{false};
    bool                           tlb_flush_pending{false};
#ifdef OZ_DEBUG
    bool                           test_pf_occurred{false};
#endif

    // CDT release hook invoked by ~BoundCpuBaseSchedData()
    static void on_base_sched_cslot_released(CpuLocal* owner, SchedNode* old_sched);
};

static_assert(__builtin_offsetof(CpuLocal, scratch_user_rsp) == 0);
static_assert(__builtin_offsetof(CpuLocal, kernel_stack_top) == 8);
static_assert(__builtin_offsetof(CpuLocal, current_trap_frame_end) == 16);
static_assert(__builtin_offsetof(CpuLocal, current_thread) == 24);
static_assert(__builtin_offsetof(CpuLocal, self) == 32);
static_assert(sizeof(CpuLocal) % 64 == 0);

inline CpuLocal& get_cpu_local() {
    return *oz::arch::read_cpu_local_ptr();
}

extern CpuLocal& g_bsp_cpu_local;

void initCpuLocal();
void initApCpuLocal(std::uint32_t cpu_id);
CpuLocal& get_cpu_local_storage(std::uint32_t cpu_id);
CpuLocal* get_cpu_local_by_id(std::uint32_t cpu_id) noexcept;
std::uint64_t online_cpu_mask() noexcept;
std::uint32_t online_cpu_count() noexcept;
std::uint32_t detected_cpu_count() noexcept;
void set_detected_cpu_count(std::uint32_t count) noexcept;
void register_cpu_local(std::uint32_t cpu_id, CpuLocal* cpu) noexcept;
void unregister_cpu_local(std::uint32_t cpu_id, CpuLocal* cpu) noexcept;
int bind_cpu_base_sched(std::uint32_t target_cpu_id, CapSlot* sched_slot);

bool is_kernel_panicking() noexcept;
bool try_claim_kernel_panic() noexcept;

std::uint64_t getKernelStackTop(std::uint32_t cpu_id = 0);
std::uint64_t getDfIstStackTop(std::uint32_t cpu_id = 0);
std::uint64_t getNmiIstStackTop(std::uint32_t cpu_id = 0);
std::uint64_t getMcIstStackTop(std::uint32_t cpu_id = 0);

// Rank 0 exec_lock kernel entry hook (saves user context & unlocks exec_lock lock-free).
void on_kernel_entry_from_user() noexcept;

// Active address space tracking (updates L4 active_cpus_ around CR3 switches).
void switch_active_vspace(CpuLocal& cpu, PageTableObject* next_vspace) noexcept;
void switch_to_kernel_vspace() noexcept;

// Cross-CPU synchronous TLB shootdown & asynchronous reschedule IPIs (must be called with no locks held).
void send_tlb_inv_page(std::uint64_t target_cpus, PhysFrame pml4, std::uintptr_t va) noexcept;
void send_tlb_inv_pages(std::uint64_t target_cpus, PhysFrame pml4,
                        const std::uintptr_t* vas, std::size_t count) noexcept;
void send_tlb_flush_context(std::uint64_t target_cpus, PhysFrame pml4) noexcept;
void send_tlb_flush_all(std::uint64_t target_cpus) noexcept;
void send_tlb_evict_context(std::uint64_t target_cpus, PhysFrame pml4) noexcept;
void send_resched_ipi(std::uint32_t target_cpu_id) noexcept;
void wake_idle_cpu_for_root_sched(const SchedNode* node) noexcept;

#ifdef OZ_DEBUG
using SmpTestWorkerFn = void (*)(std::uint32_t cpu_id, void* ctx);
void run_on_all_online_cpus(SmpTestWorkerFn fn, void* ctx) noexcept;
#endif

// Hybrid active-CPU discovery (hop-by-hop RefPtr pinning; safe with 0 locks or Rank 0 held).
std::uint32_t find_active_cpu_for_sched(SchedNode* node) noexcept;
std::uint32_t find_active_cpu_for_tcb(Thread* t) noexcept;

// RAII Rank 0 remote CPU stop guard (0 or 1 target CPU).
class [[nodiscard]] RemoteCpuStopGuard {
private:
    CpuLocal*     target_{nullptr};
    std::uint32_t cpu_id_{INVALID_CPU_ID};
    bool          remote_{false};

public:
    RemoteCpuStopGuard() noexcept = default;
    explicit RemoteCpuStopGuard(std::uint32_t target_cpu_id) noexcept;
    ~RemoteCpuStopGuard() noexcept;

    RemoteCpuStopGuard(const RemoteCpuStopGuard&) = delete;
    RemoteCpuStopGuard& operator=(const RemoteCpuStopGuard&) = delete;
    RemoteCpuStopGuard(RemoteCpuStopGuard&& other) noexcept
        : target_(other.target_), cpu_id_(other.cpu_id_), remote_(other.remote_) {
        other.target_ = nullptr;
        other.cpu_id_ = INVALID_CPU_ID;
        other.remote_ = false;
    }
    RemoteCpuStopGuard& operator=(RemoteCpuStopGuard&&) = delete;

    bool is_holding() const noexcept { return target_ != nullptr; }
    std::uint32_t cpu_id() const noexcept { return cpu_id_; }
    void release() noexcept;
};

// RAII Rank 0 remote CPU stop pair (0, 1, or 2 CPUs acquired in ascending CpuId order, deduplicated).
class [[nodiscard]] RemoteCpuStopPair {
private:
    CpuLocal*     targets_[2]{nullptr, nullptr};
    std::uint32_t cpu_ids_[2]{INVALID_CPU_ID, INVALID_CPU_ID};
    bool          remotes_[2]{false, false};
    std::size_t   count_{0};

    void acquire_one(std::uint32_t cid) noexcept;

public:
    RemoteCpuStopPair(std::uint32_t cpu_a, std::uint32_t cpu_b) noexcept;
    ~RemoteCpuStopPair() noexcept;

    RemoteCpuStopPair(const RemoteCpuStopPair&) = delete;
    RemoteCpuStopPair& operator=(const RemoteCpuStopPair&) = delete;
    RemoteCpuStopPair(RemoteCpuStopPair&&) = delete;
    RemoteCpuStopPair& operator=(RemoteCpuStopPair&&) = delete;

    std::size_t count() const noexcept { return count_; }
    void release() noexcept;
};

[[noreturn]] void dispatch_to_user(Thread* next);
[[noreturn]] void enter_idle_loop();
[[noreturn]] void idle_loop_body();
[[noreturn]] void kernel_panic(const char* msg);
DispatchDecision suspend_current_on_unhandled_fault(Thread* cur);

} // namespace oz
