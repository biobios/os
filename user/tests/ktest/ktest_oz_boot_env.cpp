#include "ktest_helpers.hpp"
#include <oz/boot_env/boot_env.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/rt/rt.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace oz::ktest::boot_env_test {
namespace {

std::uint32_t g_ctor_calls = 0;
std::uint64_t g_ctor_magic = 0;

[[gnu::constructor(101)]] void boot_env_test_ctor() {
    ++g_ctor_calls;
    g_ctor_magic = 0x424F4F54454E5631ULL;
}

} // namespace

struct StartupSnapshot {
    bool has_boot_info{false};
    bool initrd_nonzero{false};
    bool root_bits_12{false};
    bool reserved_kernel_slots{false};
    bool slot1_unleaked{false};
    bool ctor_ran_before_main{false};
};

StartupSnapshot g_snapshot{};

void capture_startup_snapshot(const BootInfo* boot_info) noexcept {
    g_snapshot.has_boot_info = (boot_info != nullptr && boot_info == boot_env::boot_info());
    g_snapshot.initrd_nonzero = (boot_info != nullptr && boot_info->initrd_size > 0);
    g_snapshot.root_bits_12 = (rt::RootCSpace::root_size_bits() == boot_env::ROOT_CNODE_SIZE_BITS);
    g_snapshot.reserved_kernel_slots =
        rt::RootCSpace::is_used(CAP_SELF_VSPACE) &&
        rt::RootCSpace::is_used(CAP_RAM) &&
        rt::RootCSpace::is_used(CAP_BOOTINFO) &&
        rt::RootCSpace::is_used(CAP_SELF_CNODE) &&
        rt::RootCSpace::is_used(CAP_ROOT_SCHED_NODE);
    g_snapshot.slot1_unleaked = !rt::RootCSpace::is_used(1);
    g_snapshot.ctor_ran_before_main = (g_ctor_calls == 1 && g_ctor_magic == 0x424F4F54454E5631ULL);
}

void run_oz_boot_env_tests() {
    oz::sys_debug_print("\n\r--- oz_boot_env Startup / Heap / MapFrame Tests ---\n\r");

    const bool startup_ok = g_snapshot.has_boot_info &&
                            g_snapshot.initrd_nonzero &&
                            g_snapshot.root_bits_12 &&
                            g_snapshot.reserved_kernel_slots &&
                            g_snapshot.slot1_unleaked &&
                            g_snapshot.ctor_ran_before_main;
    TEST_REPORT("OZ_BOOT_ENV", "BootInfo snapshot, RootCSpace init/reserve, no slot leak & init_array", startup_ok);

    // Verify kproto-based heap_acquire_pages() with both small and >64 KiB allocations.
    // Count used RootCSpace slots in 1..49 before/after to verify Frame cap slots are reclaimed.
    auto count_low_used = []() -> std::size_t {
        std::size_t used = 0;
        for (std::uint32_t s = 1; s < 50; ++s) {
            if (rt::RootCSpace::is_used(s)) {
                ++used;
            }
        }
        return used;
    };

    constexpr std::size_t BIG_ALLOC_SIZE = std::size_t{96} * std::size_t{1024};
    const std::size_t low_before = count_low_used();
    bool heap_ok = false;
    void* small_ptr = malloc(256);
    auto* big_ptr = static_cast<std::uint8_t*>(malloc(BIG_ALLOC_SIZE));
    if (small_ptr && big_ptr) {
        std::memset(small_ptr, 0x3C, 256);
        for (std::size_t i = 0; i < BIG_ALLOC_SIZE; ++i) {
            big_ptr[i] = static_cast<std::uint8_t>((i * 7 + 3) & 0xFFU);
        }
        heap_ok = true;
        for (std::size_t i = 0; i < BIG_ALLOC_SIZE; ++i) {
            if (big_ptr[i] != static_cast<std::uint8_t>((i * 7 + 3) & 0xFFU)) {
                heap_ok = false;
                break;
            }
        }
    }
    free(big_ptr);
    free(small_ptr);
    const std::size_t low_after = count_low_used();
    // At most 3 persistent intermediate PT slots (L3/L2/L1) may have been cached on first heap use.
    const bool slots_bounded = (low_after <= low_before + 3);
    TEST_REPORT("OZ_BOOT_ENV", "kproto heap_acquire_pages (small & 96 KiB) with Frame slot reclamation",
                heap_ok && slots_bounded);

    // Verify oz::boot_env::map_frame() with a 2-page Frame mapped at PML4[4].
    constexpr std::uint64_t MAP_TEST_VA = 0x020000000000ULL;
    bool map_ok = false;
    {
        auto frame_res = rt::RootCSpace::alloc();
        if (frame_res.is_ok()) {
            rt::OwnedCPtr frame = std::move(frame_res.value());
            if (kproto::ram::retype(boot_env::ram_cap(), CapType::Frame, 2, frame.cptr()).is_ok() &&
                boot_env::map_frame(MAP_TEST_VA, frame.cptr(), 2, MapFrameFlags::WRITABLE).is_ok()) {
                auto* words = reinterpret_cast<volatile std::uint64_t*>(MAP_TEST_VA);
                words[0] = 0x1122334455667788ULL;
                words[512] = 0x99AABBCCDDEEFF00ULL;
                map_ok = (words[0] == 0x1122334455667788ULL &&
                          words[512] == 0x99AABBCCDDEEFF00ULL);
            }
        }
        // Frame cap deleted here; mapping persists via CDT reparenting to CAP_RAM.
        if (map_ok) {
            const auto* words = reinterpret_cast<const volatile std::uint64_t*>(MAP_TEST_VA);
            map_ok = (words[0] == 0x1122334455667788ULL &&
                      words[512] == 0x99AABBCCDDEEFF00ULL);
        }
    }
    TEST_REPORT("OZ_BOOT_ENV", "map_frame() multi-page RW mapping persists across OwnedCPtr release", map_ok);
}

REGISTER_TEST_SUITE("oz_boot_env", run_oz_boot_env_tests);

} // namespace oz::ktest::boot_env_test
