#pragma once

#include "utils/utils.hpp"

namespace oz {

struct LifecycleTestResult {
    const char* suite{nullptr};
    const char* file{nullptr};
    int         line{0};
    const char* expr{nullptr};

    [[nodiscard]] constexpr bool ok() const { return suite == nullptr; }
};

[[nodiscard]] inline constexpr bool lc_eval(bool cond) noexcept {
    return cond;
}

#define LC_CHECK(cond)                                                               \
    do {                                                                             \
        if (!::oz::lc_eval(static_cast<bool>(cond))) {                               \
            return ::oz::LifecycleTestResult{suite_name, __FILE__, __LINE__, #cond}; \
        }                                                                            \
    } while (0)

#define LC_CHECK_FALSE(cond)                                                                 \
    do {                                                                                     \
        if (::oz::lc_eval(static_cast<bool>(cond))) {                                        \
            return ::oz::LifecycleTestResult{suite_name, __FILE__, __LINE__, "!(" #cond ")"};\
        }                                                                                    \
    } while (0)

inline void report_lifecycle_test_failure(const LifecycleTestResult& r) {
    dprint("[Kernel] Capability Lifecycle FAILED in suite '");
    dprint(r.suite ? r.suite : "(unknown)");
    dprint("' at ");
    dprint(r.file ? r.file : "(unknown)");
    dprint(":");
    dprint_dec(r.line);
    dprint(" : ");
    dprint(r.expr ? r.expr : "(unknown)");
    dprint("\n\r");
}

} // namespace oz
