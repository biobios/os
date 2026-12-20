#pragma once

#include <type_traits>
#include <utility>

namespace oz {

template <typename Fn>
class [[nodiscard]] ScopeExit {
private:
    Fn fn_;

public:
    template <typename F>
        requires (!std::is_same_v<std::remove_cvref_t<F>, ScopeExit>)
    constexpr explicit ScopeExit(F&& fn) : fn_(std::forward<F>(fn)) {}
    ~ScopeExit() { fn_(); }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    ScopeExit(ScopeExit&&) = delete;
    ScopeExit& operator=(ScopeExit&&) = delete;
};

template <typename Fn>
class [[nodiscard]] ScopeRollback {
private:
    Fn   fn_;
    bool active_{true};

public:
    template <typename F>
        requires (!std::is_same_v<std::remove_cvref_t<F>, ScopeRollback>)
    constexpr explicit ScopeRollback(F&& fn) : fn_(std::forward<F>(fn)) {}
    ~ScopeRollback() {
        if (active_) {
            fn_();
        }
    }

    void dismiss() noexcept { active_ = false; }
    bool active() const noexcept { return active_; }

    ScopeRollback(const ScopeRollback&) = delete;
    ScopeRollback& operator=(const ScopeRollback&) = delete;
    ScopeRollback(ScopeRollback&&) = delete;
    ScopeRollback& operator=(ScopeRollback&&) = delete;
};

template <typename Fn>
[[nodiscard]] constexpr ScopeExit<std::decay_t<Fn>> make_scope_exit(Fn&& fn) {
    return ScopeExit<std::decay_t<Fn>>(std::forward<Fn>(fn));
}

template <typename Fn>
[[nodiscard]] constexpr ScopeRollback<std::decay_t<Fn>> make_scope_rollback(Fn&& fn) {
    return ScopeRollback<std::decay_t<Fn>>(std::forward<Fn>(fn));
}

} // namespace oz
