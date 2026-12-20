#pragma once

#include "core/Capability.hpp"
#include <oz/SchedTypes.hpp>
#include <cstdint>

namespace oz {

class Thread;
class Notification;
struct SchedDomain;
struct SchedNodeChainLocation;

enum class ThreadState : std::uint8_t;

class SchedNode : public ObjectHeader {
    friend class Scheduler;
    friend struct SchedDomain;
    friend void cartesianPushDown(SchedNode* node);
    friend void cartesianPushDownPathTo(SchedNode* node);
    friend void cartesianPush(SchedNode*& root, SchedNode* running, SchedNode* target);
    friend void cartesianPopLeaf(SchedNode*& root, SchedNode* leaf);
    friend SchedNode* cartesianSplitAt(SchedNode*& root, SchedNode* expired, std::uint64_t elapsed);
    friend SchedNode* cartesianZipMerge(SchedNode* left_tree, SchedNode* right_tree);
    friend SchedNodeChainLocation locate_sched_node_chain(SchedNode* node);
    friend SchedNode* find_frozen_root(SchedNode* node);
    friend void unwind_frozen_from_caller(SchedNode* root, SchedNode* prev, SchedReason reason, std::uint64_t detail);
    friend void unwind_frozen_tail(SchedNode* root, SchedNode* tail, SchedReason reason, std::uint64_t detail, bool orphan_tail);
    friend int test_cartesian_tree_algorithms();

public:
    // --- タイムスライス・仮想時間 ---
    std::uint64_t remaining_us{0};               // メモリ上の記録残り時間 (us: RemainingTime)

    // --- バインド情報 ---
    Thread* thread{nullptr};                     // 紐づくスレッド

    bool is_infinite{false};                     // ルート SchedNode 専用: 無限仮想時間フラグ

private:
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

    // --- 直近アンワインド理由 (Pull 型照会用) ---
    SchedReason   last_unwind_reason_{SchedReason::NONE};
    std::uint64_t last_unwind_detail_{0};

    inline void resetCartesian() {
        cartesian_parent = nullptr;
        cartesian_left = nullptr;
        cartesian_right = nullptr;
        lazy_delta = 0;
    }

public:
    // CDT-participating bound notification CSlot
    alignas(64) Capability bound_notif_cslot{};
    // CDT-participating delegation link CSlot (caller -> callee)
    alignas(64) Capability callee_cslot{};

    static void on_callee_cslot_released(SchedNode* caller, SchedNode* callee);
    void detach_callee_link();

    SchedNode();
    ~SchedNode();

    SchedNodeState get_state() const { return state; }
    SchedNode* get_caller() const { return caller_sched; }
    SchedNode* get_callee() const { return callee_sched; }
    SchedNode* get_tail() const { return tail_sched; }
    SchedDomain* get_owner_domain() const { return owner_domain; }
    std::uint64_t get_lazy_delta() const { return lazy_delta; }

    void record_unwind(SchedReason reason, std::uint64_t detail = 0) {
        last_unwind_reason_ = reason;
        last_unwind_detail_ = detail;
    }
    SchedReason last_unwind_reason() const { return last_unwind_reason_; }
    std::uint64_t last_unwind_detail() const { return last_unwind_detail_; }
    void clear_last_unwind() {
        last_unwind_reason_ = SchedReason::NONE;
        last_unwind_detail_ = 0;
    }

    inline void detach_chain_links_to_wait_start() {
        if (!callee_cslot.is_null()) {
            kernel_panic("SchedNode::detach_chain_links_to_wait_start: callee_cslot still bound");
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
        thread = nullptr;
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
        auto cap = TypedCap<SchedNodeData>::from(&callee_cslot);
        return cap ? cap->sched_node : nullptr;
    }

    bool is_dispatch_ready() const;

    SchedNodeDispatchState dispatch_state() const;

    bool has_remaining_time() const {
        return is_infinite || get_effective_remaining() > 0;
    }

    Notification* get_bound_notification() const {
        auto cap = TypedCap<SendNotificationData>::from(&bound_notif_cslot);
        return cap ? cap->notification : nullptr;
    }
    NotifMask get_bound_mask() const {
        auto cap = TypedCap<SendNotificationData>::from(&bound_notif_cslot);
        return cap ? NotifMask{cap->mask[0], cap->mask[1]} : NotifMask{};
    }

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
void unwind_frozen_from_caller(SchedNode* root, SchedNode* prev, SchedReason reason, std::uint64_t detail = 0);
void unwind_frozen_tail(SchedNode* root, SchedNode* tail, SchedReason reason, std::uint64_t detail = 0, bool orphan_tail = false);

static_assert(alignof(SchedNode) >= 8, "SchedNode must be at least 8-byte aligned");
static_assert(!__is_polymorphic(SchedNode), "SchedNode must be non-polymorphic");

} // namespace oz
