#pragma once

#include "core/Capability.hpp"
#include <oz/SchedTypes.hpp>
#include <cstdint>

namespace oz {

class Thread;
class Notification;
struct BatonDomain;
struct BatonChainLocation;

enum class ThreadState : std::uint8_t;

class Baton : public ObjectHeader {
    friend class Scheduler;
    friend struct BatonDomain;
    friend void cartesianPushDown(Baton* node);
    friend void cartesianPushDownPathTo(Baton* node);
    friend void cartesianPush(Baton*& root, Baton* running, Baton* target);
    friend void cartesianPopLeaf(Baton*& root, Baton* leaf);
    friend Baton* cartesianSplitAt(Baton*& root, Baton* expired, std::uint64_t elapsed);
    friend Baton* cartesianZipMerge(Baton* left_tree, Baton* right_tree);
    friend BatonChainLocation locate_baton_chain(Baton* b);
    friend Baton* find_frozen_root(Baton* b);
    friend void remove_from_frozen_cartesian(Baton* root, Baton* target);
    friend void unwind_frozen_tail(Baton* root, Baton* tail, SchedReason reason, std::uint64_t detail);
    friend int test_cartesian_tree_algorithms();

public:
    // --- タイムスライス・仮想時間 ---
    std::uint64_t quantum{0};                    // 直近スイッチ時に明示指定されたクォンタム (us)
    union {
        std::uint64_t remaining{0};              // メモリ上の記録残り時間 (us)
        std::uint64_t budget;                    // 既存コード互換用エイリアス
    };
    std::uint64_t last_sync_tsc{0};              // 最終同期TSC
    std::uint64_t subchain_consumed_offset{0};   // 分断中累積消費時間 (デバッグ・復帰検証用)

    // --- バインド情報 ---
    Thread* thread{nullptr};                     // 紐づくスレッド

    // Global registry intrusive list
    Baton* reg_prev_{nullptr};
    Baton* reg_next_{nullptr};

    bool is_infinite{false};                     // ルートバトン専用: 無限仮想時間フラグ

private:
    BatonState state{BatonState::IDLE};          // バトン状態マシン

    // --- 委譲チェーン (Call Stack) ポインタ ---
    Baton* caller_baton{nullptr};                // 呼出元バトン (親方向)
    Baton* callee_baton{nullptr};                // 呼出先バトン (子方向)
    Baton* tail_baton{nullptr};                  // サブチェーンの真の実行末尾 ★フォワーディング用

    // --- デカルト木 (Cartesian Tree) ポインタ (計24バイト) ---
    Baton* cartesian_parent{nullptr};            // 木の親ノード
    Baton* cartesian_left{nullptr};              // 左の子 (自分より親側の最小ノード)
    Baton* cartesian_right{nullptr};             // 右の子 (自分より子側の最小ノード ★定理1)

    // --- 中断サブチェーン管理 & 遅延評価タグ ---
    Baton* sub_min_baton{nullptr};               // 配下サブチェーンの最短ノードキャッシュ
    std::uint64_t lazy_delta{0};                 // 部分木に未適用の遅延減算タグ (Push-Down用 ★O(1)分断)

    // --- Metadata ---
    BatonDomain* owner_domain{nullptr};          // Top-most baton (caller_baton == nullptr) owning domain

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

    Baton();
    ~Baton();

    BatonState get_state() const { return state; }
    Baton* get_caller() const { return caller_baton; }
    Baton* get_callee() const { return callee_baton; }
    Baton* get_tail() const { return tail_baton; }
    BatonDomain* get_owner_domain() const { return owner_domain; }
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

    void detach_from_execution();

    inline void detach_chain_links_to_idle() {
        resetCartesian();
        owner_domain  = nullptr;
        caller_baton  = nullptr;
        callee_baton  = nullptr;
        tail_baton    = nullptr;
        sub_min_baton = nullptr;
        state         = BatonState::IDLE;
    }

    inline void reset_to_idle(bool clear_budget = false) {
        detach_chain_links_to_idle();
        thread = nullptr;
        if (clear_budget) {
            remaining = 0;
            quantum   = 0;
        }
    }

    inline void set_budget(std::uint64_t budget_us) {
        quantum    = budget_us;
        remaining  = budget_us;
        lazy_delta = 0;
    }

    inline std::uint64_t get_effective_remaining() const {
        if (is_infinite) return ~0ULL;
        return (remaining > lazy_delta) ? (remaining - lazy_delta) : 0;
    }

    bool is_in_chain() const {
        return state == BatonState::RUNNING || state == BatonState::WAIT_RETURN;
    }

    bool is_dispatch_ready() const;

    BatonDispatchState dispatch_state() const;

    bool has_budget() const {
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

class BatonNotifyTx {
    Baton* baton_{nullptr};
    BatonDispatchState before_{BatonDispatchState::Unready};

public:
    explicit BatonNotifyTx(Baton* b)
        : baton_(b), before_(b ? b->dispatch_state() : BatonDispatchState::Unready) {}

    BatonNotifyTx(const BatonNotifyTx&) = delete;
    BatonNotifyTx& operator=(const BatonNotifyTx&) = delete;
    BatonNotifyTx(BatonNotifyTx&&) = delete;
    BatonNotifyTx& operator=(BatonNotifyTx&&) = delete;

    ~BatonNotifyTx() { commit(); }

    void commit() {
        if (!baton_) return;
        Baton* b = baton_;
        baton_ = nullptr;
        if (before_ == BatonDispatchState::Unready &&
            b->dispatch_state() == BatonDispatchState::Ready) {
            b->signal_bound_notif();
        }
    }

    void cancel() { baton_ = nullptr; }
};

void unbind_thread_from_all_batons(Thread* ctx);

struct BatonChainLocation {
    Baton*       head{nullptr};        // Top-most baton (caller_baton == nullptr)
    Baton*       frozen_root{nullptr}; // Non-null iff head->state == BatonState::WAIT_START
    BatonDomain* domain{nullptr};      // Non-null iff head->owner_domain != nullptr
};
BatonChainLocation locate_baton_chain(Baton* b);

Baton* find_frozen_root(Baton* b);
inline Baton* resolve_notify_baton(Baton* active_b) {
    if (!active_b) return nullptr;
    if (Baton* frozen_root = find_frozen_root(active_b)) {
        return frozen_root;
    }
    return active_b;
}
void remove_from_frozen_cartesian(Baton* root, Baton* target);
void unwind_frozen_tail(Baton* root, Baton* tail, SchedReason reason, std::uint64_t detail = 0);

static_assert(alignof(Baton) >= 8, "Baton must be at least 8-byte aligned");
static_assert(!__is_polymorphic(Baton), "Baton must be non-polymorphic");

} // namespace oz
