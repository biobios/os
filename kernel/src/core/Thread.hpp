#pragma once
#include <cstdint>
#include <oz/Cptr.hpp>
#include "core/ExecutionContext.hpp"
#include "core/Channel.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "core/Baton.hpp"
#include "core/Syscall.hpp"

namespace oz {

class Endpoint;
using ChannelEndpoint = Endpoint;
class Notification;
class IRQHandler;

class Thread : public ExecutionContext {
public:
    Thread* next{nullptr};              // For Scheduler ready queue
    Thread* next_waiter{nullptr};       // For Mutex wait queue / Channel wait queue
    Thread* next_zombie{nullptr};       // For Reaper cleanup queue

    // For blocking IPC recv
    int ipc_error{0};

    Endpoint* fault_ep{nullptr};

    // 親（スケジューラ）の起床通知用Notification
    Notification* sched_notif{nullptr};
    std::uint64_t sched_badge{0};

    // --- 割り込みハンドラ情報 ---
    IRQHandler* bound_irq_handler{nullptr};    // バインドされている IRQHandler (任意)
    Notification* bound_notification{nullptr}; // タイムアウト等を受け取る通知先
    SavedInterruptFrame saved_frame{};          // 割り込み時の被プリエンプト退避フレーム
    Thread* next_nested_irq{nullptr};           // ネスト割り込み時のスタックリンク

    // Baton Scheduling Context (Dual Baton Model)
    Baton* own_baton{nullptr};          // スレッド固有のバトン (sys_tcb_bind_baton で設定)
    Baton* borrowed_baton{nullptr};     // sys_call またはハードウェアIRQから借用したバトン

    Thread* reply_target{nullptr};      // 返信先スレッド (borrowed_baton の持主)
    Thread* pending_server{nullptr};    // 自身が sys_call 待機している相手サーバー

    // IPC CNode Windows (Hybrid Cap Transfer ABI)
    std::uint64_t send_cnode_cptr{CPTR_ROOT};
    std::uint64_t recv_cnode_cptr{CPTR_ROOT};
    bool reply_grant_allowed{false};

    // IPC Register State & Trapframe Update
    SyscallFrame* syscall_frame{nullptr};
    std::uint64_t ipc_data[5]{0, 0, 0, 0, 0};
    std::uint64_t saved_rax{0};
    std::uint64_t saved_rdi{0};
    std::uint64_t saved_rsi{0};
    std::uint64_t ipc_badge{0};
    std::uint64_t fault_badge{0};
    bool          ipc_has_grant{false};

    // 現在ディスパッチされているアクティブバトン
    Baton* get_active_baton() const override {
        return borrowed_baton ? borrowed_baton : own_baton;
    }

    inline bool is_irq_handling() const {
        return borrowed_baton && borrowed_baton->is_irq_baton;
    }

    // User-space scheduling and cancellation support
    Endpoint* blocking_ep{nullptr};
    bool ipc_cancelled{false};

    bool detach_ipc_wait_state();
    bool cancel_ipc_raw();
    bool cancel_ipc();

    Thread(std::uint64_t id, void* stack, std::uint64_t size, PageBlock<> block, std::uint8_t level,
           PhysicalAddress<PageTable> pml4_phys = PhysicalAddressProvider::nullPhysicalAddress<PageTable>());
    ~Thread() override;

    bool isInterruptThread() const override { return false; }
};

void register_thread(Thread* t);
void unregister_thread(Thread* t);
Thread* get_thread_by_id(std::uint64_t id);
void dump_threads();

void for_each_registered_thread_impl(void (*callback)(Thread*, void*), void* data);

template <typename Fn>
inline void for_each_registered_thread(Fn&& fn) {
    auto cb = [](Thread* t, void* user) {
        (*reinterpret_cast<std::decay_t<Fn>*>(user))(t);
    };
    for_each_registered_thread_impl(cb, const_cast<void*>(reinterpret_cast<const void*>(&fn)));
}

extern "C" [[noreturn]] void load_context_noreturn(void* next_rsp);

extern "C" void switch_context(void** old_rsp, void* new_rsp);
extern "C" void thread_stub();

} // namespace oz
