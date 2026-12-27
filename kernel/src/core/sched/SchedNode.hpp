#pragma once

#include "core/cap/Capability.hpp"
#include "core/sched/SchedDomain.hpp"
#include <oz/SchedTypes.hpp>
#include <cstdint>

namespace oz {

class Thread;
class Notification;
class DeferredSignalList;
struct SchedDomain;
struct SchedNodeChainLocation;

enum class ThreadState : std::uint8_t;

enum class UnwindReason : std::uint8_t {
    Timeout,
    Blocked,
    Orphaned,
    Revoked,
};

class SchedNode : public ObjectHeader {
    friend class Scheduler;
    friend class IRQHandler;
    friend struct SchedDomain;
    friend void cartesianPushDown(SchedNode* node);
    friend void cartesianPushDownPathTo(SchedNode* node);
    friend void cartesianPush(SchedNode*& root, SchedNode* running, SchedNode* target);
    friend void cartesianPopLeaf(SchedNode*& root, SchedNode* leaf);
    friend SchedNode* cartesianSplitAt(SchedNode*& root, SchedNode* target, std::uint64_t elapsed);
    friend SchedNode* cartesianZipMerge(SchedNode* left_tree, SchedNode* right_tree);
    friend SchedNodeChainLocation locate_sched_node_chain(SchedNode* node);
    friend SchedNode* find_frozen_root(SchedNode* node);
    friend void unwind_frozen_from_caller(SchedNode* root, SchedNode* prev);
    friend void unwind_frozen_tail(SchedNode* root, SchedNode* tail);
    friend int test_cartesian_tree_algorithms();

public:
    mutable Spinlock<LockClass::SchedNode> state_lock_{"sched_node_state"};

    // --- タイムスライス・仮想時間 ---
    std::uint64_t remaining_us{0};               // メモリ上の記録残り時間 (us: RemainingTime)

    bool is_infinite{false};                     // ルート SchedNode 専用: 無限仮想時間フラグ
    bool is_virtual_root{false};                 // CpuLocal::virtual_base_sched / IRQHandler::virtual_sched 専用

private:
    std::atomic<std::uint32_t> bound_base_cpu_id_{INVALID_CPU_ID}; // BaseDomain バインド先 cpu_id
    SchedNodeState state{SchedNodeState::WAIT_START}; // SchedNode 状態マシン

    // --- 委譲チェーン (Call Stack) ポインタ ---
    SchedNode* caller_sched{nullptr};            // 呼出元 SchedNode (親方向)
    SchedNode* callee_sched{nullptr};            // 呼出先 SchedNode (子方向)
    SchedNode* tail_sched{nullptr};              // サブチェーンの真の実行末尾 ★フォワーディング用

    // --- デカルト木 (Cartesian Tree) ポインタ (計24バイト) ---
    SchedNode* cartesian_parent{nullptr};        // 木の親ノード
    SchedNode* cartesian_left{nullptr};          // 左の子 (自分より親側の最小ノード)
    SchedNode* cartesian_right{nullptr};         // 右の子 (自分より子側の最小ノード ★定理1)

    // --- 中断サブチェーン管理 & 遅延評価タグ ---
    SchedNode* sub_min_sched{nullptr};           // 配下サブチェーンの最短ノードキャッシュ
    std::uint64_t lazy_delta{0};                 // 部分木に未適用の遅延減算タグ (Push-Down用 ★O(1)分断)

    // --- Metadata ---
    SchedDomain* owner_domain{nullptr};          // Top-most SchedNode (caller_sched == nullptr) owning domain

    inline void resetCartesian() {
        cartesian_parent = nullptr;
        cartesian_left = nullptr;
        cartesian_right = nullptr;
        lazy_delta = 0;
    }

public:
    // CDT-participating bound notification CSlot
    alignas(64) SendNotifSlot bound_notif_cslot{};
    // CDT-participating delegation link CSlot (caller -> callee)
    alignas(64) BoundCalleeSchedSlot callee_cslot{};
    // CDT-participating reverse delegation link CSlot (callee -> caller)
    alignas(64) BoundCallerSchedSlot caller_cslot{};
    // CDT-participating bound TCB CSlot (SchedNode -> owner Thread)
    alignas(64) BoundSchedTcbSlot tcb_cslot{};

    static void on_callee_cslot_released(SchedNode* caller, SchedNode* callee);
    static void on_caller_cslot_released(SchedNode* callee, SchedNode* caller);
    static void on_tcb_cslot_released(SchedNode* sched, Thread* t);
    void detach_callee_link();
    void attach_prelinked_callee(SchedNode* child, DeferredSignalList* out_deferred = nullptr);
    SchedNode* detachCalleeFromTree(SchedNode*& tree_root, SchedNode* old_tail);

private:
    static void on_delegation_link_released(SchedNode* caller, SchedNode* callee);

public:

    SchedNode();
    ~SchedNode();

    Spinlock<LockClass::SchedNode>& state_lock() const noexcept { return state_lock_; }

    SchedNodeState get_state() const { return state; }
    SchedNode* get_caller() const { return caller_sched; }
    SchedNode* get_callee() const { return callee_sched; }
    SchedNode* get_tail() const { return tail_sched; }
    SchedDomain* get_owner_domain() const { return owner_domain; }
    std::uint64_t get_lazy_delta() const { return lazy_delta; }
    std::uint32_t bound_base_cpu_id() const noexcept {
        return bound_base_cpu_id_.load(std::impl::memory_order::acquire);
    }
    void set_bound_base_cpu(std::uint32_t cid) noexcept {
        bound_base_cpu_id_.store(cid, std::impl::memory_order::release);
    }

    inline void detach_chain_links_to_wait_start() {
        if (!callee_cslot.is_null()) {
            kernel_panic("SchedNode::detach_chain_links_to_wait_start: callee_cslot still bound");
        }
        if (!caller_cslot.is_null()) {
            kernel_panic("SchedNode::detach_chain_links_to_wait_start: caller_cslot still bound");
        }
        resetCartesian();
        owner_domain  = nullptr;
        caller_sched  = nullptr;
        callee_sched  = nullptr;
        tail_sched    = nullptr;
        sub_min_sched = nullptr;
        state         = SchedNodeState::WAIT_START;
    }

    inline void reset_to_wait_start(bool clear_remaining = false) {
        detach_chain_links_to_wait_start();
        if (clear_remaining) {
            remaining_us = 0;
        }
    }

    inline void set_remaining_time(std::uint64_t time_limit_us) {
        remaining_us = time_limit_us;
        lazy_delta   = 0;
    }

    inline std::uint64_t get_effective_remaining() const {
        if (is_infinite) return ~0ULL;
        return (remaining_us > lazy_delta) ? (remaining_us - lazy_delta) : 0;
    }

    bool is_in_chain() const {
        return state == SchedNodeState::RUNNING || state == SchedNodeState::WAIT_RETURN;
    }

    bool is_frozen_root() const {
        return state == SchedNodeState::WAIT_START && callee_sched != nullptr;
    }

    SchedNode* get_bound_callee() const {
        const auto* cap = callee_cslot.get();
        return cap ? cap->sched_node.get() : nullptr;
    }

    SchedNode* get_bound_caller() const {
        const auto* cap = caller_cslot.get();
        return cap ? cap->sched_node.get() : nullptr;
    }

    Thread* get_bound_tcb() const {
        const auto* cap = tcb_cslot.get();
        return cap ? cap->thread.get() : nullptr;
    }

    Thread* get_effective_thread() const;

    bool is_dispatch_ready() const;

    SchedNodeDispatchState dispatch_state() const;

    bool has_remaining_time() const {
        return is_infinite || get_effective_remaining() > 0;
    }

    Notification* get_bound_notification() const {
        const auto* cap = bound_notif_cslot.get();
        return cap ? cap->notification.get() : nullptr;
    }
    NotifMask get_bound_mask() const {
        const auto* cap = bound_notif_cslot.get();
        return cap ? NotifMask{cap->mask[0], cap->mask[1]} : NotifMask{};
    }

    void collect_bound_notif_locked(DeferredSignalList& out) const;
    void signal_bound_notif();
};

class SchedNodeNotifyTx {
    SchedNode* node_{nullptr};
    SchedNodeDispatchState before_{SchedNodeDispatchState::Unready};

public:
    explicit SchedNodeNotifyTx(SchedNode* n)
        : node_(n), before_(n ? n->dispatch_state() : SchedNodeDispatchState::Unready) {}

    SchedNodeNotifyTx(const SchedNodeNotifyTx&) = delete;
    SchedNodeNotifyTx& operator=(const SchedNodeNotifyTx&) = delete;
    SchedNodeNotifyTx(SchedNodeNotifyTx&&) = delete;
    SchedNodeNotifyTx& operator=(SchedNodeNotifyTx&&) = delete;

    ~SchedNodeNotifyTx() { commit(); }

    void commit() {
        if (!node_) return;
        SchedNode* n = node_;
        node_ = nullptr;
        if (before_ == SchedNodeDispatchState::Unready &&
            n->dispatch_state() == SchedNodeDispatchState::Ready) {
            n->signal_bound_notif();
        }
    }

    void cancel() { node_ = nullptr; }
};

struct DeferredSchedNotify {
    SchedNode*             target{nullptr};
    SchedNodeDispatchState before{SchedNodeDispatchState::Unready};

    void commit() {
        if (!target) return;
        SchedNode* n = target;
        target = nullptr;
        if (before == SchedNodeDispatchState::Unready &&
            n->dispatch_state() == SchedNodeDispatchState::Ready) {
            n->signal_bound_notif();
        }
    }

    void cancel() { target = nullptr; }
};

struct SchedNodeChainLocation {
    SchedNode*   head{nullptr};        // Top-most SchedNode (caller_sched == nullptr)
    SchedNode*   frozen_root{nullptr}; // Non-null iff head->is_frozen_root()
    SchedDomain* domain{nullptr};      // Non-null iff head->owner_domain != nullptr
};
SchedNodeChainLocation locate_sched_node_chain(SchedNode* node);

SchedNode* find_frozen_root(SchedNode* node);
inline SchedNode* resolve_notify_sched_node(SchedNode* active_node) {
    if (!active_node) return nullptr;
    if (SchedNode* frozen_root = find_frozen_root(active_node)) {
        return frozen_root;
    }
    return active_node;
}
void unwind_frozen_from_caller(SchedNode* root, SchedNode* prev);
void unwind_frozen_tail(SchedNode* root, SchedNode* tail);

static_assert(alignof(SchedNode) >= 8, "SchedNode must be at least 8-byte aligned");
static_assert(!__is_polymorphic(SchedNode), "SchedNode must be non-polymorphic");

} // namespace oz
