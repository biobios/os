#pragma once

#include "syscall.hpp"

namespace oz::test {

inline int g_test_passes = 0;
inline int g_test_failures = 0;

inline void int_to_str(std::uint64_t val, char* buf, std::size_t buf_size) {
    if (buf_size == 0) return;
    if (val == 0) {
        if (buf_size >= 2) {
            buf[0] = '0';
            buf[1] = '\0';
        } else {
            buf[0] = '\0';
        }
        return;
    }
    char temp[24];
    int len = 0;
    while (val > 0 && len < 23) {
        temp[len++] = static_cast<char>('0' + (val % 10));
        val /= 10;
    }
    std::size_t out_len = static_cast<std::size_t>(len);
    if (out_len >= buf_size) {
        out_len = buf_size - 1;
    }
    for (std::size_t i = 0; i < out_len; i++) {
        buf[i] = temp[len - 1 - i];
    }
    buf[out_len] = '\0';
}

inline void report(const char* suite, const char* name, bool passed,
                   const char* file = nullptr, int line = 0, const char* detail = nullptr) {
    if (passed) {
        oz::sys_debug_print("[");
        oz::sys_debug_print(suite);
        oz::sys_debug_print("][PASS] ");
        oz::sys_debug_print(name);
        oz::sys_debug_print("\n\r");
        g_test_passes++;
    } else {
        oz::sys_debug_print("[");
        oz::sys_debug_print(suite);
        oz::sys_debug_print("][FAIL] ");
        oz::sys_debug_print(name);
        if (file && line > 0) {
            oz::sys_debug_print(" (at ");
            oz::sys_debug_print(file);
            oz::sys_debug_print(":");
            char l_buf[16];
            int_to_str(static_cast<std::uint64_t>(line), l_buf, sizeof(l_buf));
            oz::sys_debug_print(l_buf);
            oz::sys_debug_print(")");
        }
        if (detail && detail[0] != '\0') {
            oz::sys_debug_print(" - ");
            oz::sys_debug_print(detail);
        }
        oz::sys_debug_print("\n\r");
        g_test_failures++;
    }
}

inline void print_summary(const char* suite) {
    oz::sys_debug_print("\n\r========================================================\n\r");
    oz::sys_debug_print(" [");
    oz::sys_debug_print(suite);
    oz::sys_debug_print(" SUMMARY]\n\r");

    char num_buf[32];

    oz::sys_debug_print(" Passes:   ");
    int_to_str(static_cast<std::uint64_t>(g_test_passes), num_buf, sizeof(num_buf));
    oz::sys_debug_print(num_buf);
    oz::sys_debug_print("\n\r");

    oz::sys_debug_print(" Failures: ");
    int_to_str(static_cast<std::uint64_t>(g_test_failures), num_buf, sizeof(num_buf));
    oz::sys_debug_print(num_buf);
    oz::sys_debug_print("\n\r");

    if (g_test_failures == 0) {
        oz::sys_debug_print("\n\r >>> ALL TESTS PASSED! <<<\n\r");
    } else {
        oz::sys_debug_print("\n\r >>> SOME TESTS FAILED! <<<\n\r");
    }
    oz::sys_debug_print("========================================================\n\r");
}

inline void exit_qemu() {
    // 0x10 -> exit code 33 (success)
    // 0x11 -> exit code 35 (failure)
    std::uint8_t exit_val = (g_test_failures == 0) ? 0x10 : 0x11;
    oz::sys_ioport_write(oz::CAP_ROOT_IOPORT, 0xf4, exit_val, 1);
    oz::sys_park();
}

struct alignas(16) TestSuite {
    const char* name;
    void (*fn)();
};
static_assert(sizeof(TestSuite) == 16 && alignof(TestSuite) == 16,
              "TestSuite must be 16-byte aligned and sized for ELF section array");

inline bool str_contains(const char* haystack, const char* needle) {
    if (!needle || needle[0] == '\0') return true;
    if (!haystack) return false;
    for (std::size_t i = 0; haystack[i] != '\0'; ++i) {
        std::size_t j = 0;
        while (needle[j] != '\0' && haystack[i + j] == needle[j]) {
            ++j;
        }
        if (needle[j] == '\0') return true;
    }
    return false;
}

extern "C" {
extern const TestSuite __ktest_suites_start[];
extern const TestSuite __ktest_suites_end[];
}

inline std::size_t run_registered_suites(const char* filter) {
    if (filter && filter[0] != '\0') {
        oz::sys_debug_print(" [KTEST] Filter: ");
        oz::sys_debug_print(filter);
        oz::sys_debug_print("\n\r");
    }
    auto start_addr = reinterpret_cast<std::uintptr_t>(__ktest_suites_start);
    auto end_addr = reinterpret_cast<std::uintptr_t>(__ktest_suites_end);
    std::size_t ran = 0;
    for (std::uintptr_t addr = start_addr; addr + sizeof(TestSuite) <= end_addr;
         addr += sizeof(TestSuite)) {
        const auto* suite = reinterpret_cast<const TestSuite*>(addr);
        if (suite->name && suite->fn && str_contains(suite->name, filter)) {
            suite->fn();
            ++ran;
        }
    }
    return ran;
}

} // namespace oz::test

#ifndef KTEST_FILTER
#define KTEST_FILTER ""
#endif

#define REGISTER_TEST_SUITE(suite_name, suite_fn)                                \
    [[gnu::section(".ktest_suites"), gnu::used, maybe_unused]]                   \
    static const ::oz::test::TestSuite ktest_suite_entry_##suite_fn = {          \
        (suite_name), &(suite_fn)                                                \
    }

#define TEST_REPORT(suite, name, cond) oz::test::report(suite, name, (cond), __FILE__, __LINE__)
#define TEST_REPORT_DETAIL(suite, name, cond, detail) oz::test::report(suite, name, (cond), __FILE__, __LINE__, (detail))
#define TEST_ASSERT(suite, name, cond) do { \
    bool _c = (cond); \
    oz::test::report(suite, name, _c, __FILE__, __LINE__); \
    if (!_c) return; \
} while (0)
