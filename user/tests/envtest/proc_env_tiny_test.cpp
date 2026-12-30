#include <oz/Cptr.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/rt/rt.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>

OZ_PROC_CNODE_AND_MANIFEST(4, (oz::proc_env::Manifest{
    .initial_heap_size = 64ULL * 1024ULL,
    .magic = oz::proc_env::Manifest::MAGIC,
    .version = oz::proc_env::Manifest::VERSION,
    .stack_size = 16384,
    .root_cnode_size_bits = 4,
    .heap_policy = oz::proc_env::HeapPolicy::Premapped,
    .reserved = {},
    .provides = {"svc/tiny_demo"},
    .required = {"stdout", "data/greeting", "result_notif"},
}));

namespace {

std::uint32_t g_ctor_101_calls = 0;
std::uint32_t g_ctor_102_calls = 0;
std::uint32_t g_ctor_order_count = 0;
std::uint32_t g_ctor_order[2]{};
std::uint32_t g_global_obj_calls = 0;
std::uint64_t g_global_obj_magic = 0;

[[gnu::constructor(101)]] void tiny_ctor_101() {
    ++g_ctor_101_calls;
    if (g_ctor_order_count < 2) {
        g_ctor_order[g_ctor_order_count++] = 101;
    }
}

[[gnu::constructor(102)]] void tiny_ctor_102() {
    ++g_ctor_102_calls;
    if (g_ctor_order_count < 2) {
        g_ctor_order[g_ctor_order_count++] = 102;
    }
}

struct GlobalInitObj {
    GlobalInitObj() noexcept {
        ++g_global_obj_calls;
        g_global_obj_magic = 0x54494E59494E4954ULL;
    }
};

// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
GlobalInitObj g_global_init_obj;

[[nodiscard]] bool streq(const char* a, const char* b) noexcept {
    if (!a || !b) {
        return false;
    }
    std::size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        ++i;
    }
    return a[i] == b[i];
}

} // namespace

extern "C" int oz_main(int argc, const char* const* argv) {
    std::uint64_t pass_mask = 0;

    // Bit 0: .init_array executed in priority order + global C++ ctor before oz_main.
    const bool init_array_ok = (g_ctor_101_calls == 1 &&
                                g_ctor_102_calls == 1 &&
                                g_ctor_order_count == 2 &&
                                g_ctor_order[0] == 101 &&
                                g_ctor_order[1] == 102 &&
                                g_global_obj_calls == 1 &&
                                g_global_obj_magic == 0x54494E59494E4954ULL);
    if (init_array_ok) {
        pass_mask |= (1ULL << 0);
    }

    // Bit 1: argc / argv propagation including spaced argument and trailing nullptr.
    const bool argv_ok = (argc == 3 &&
                          argv != nullptr &&
                          streq(argv[0], "proc_env_tiny_test") &&
                          streq(argv[1], "alpha") &&
                          streq(argv[2], "spaced arg") &&
                          argv[3] == nullptr);
    if (argv_ok) {
        pass_mask |= (1ULL << 1);
    }

    // Bit 2: RootCSpace initialized with exact 4-bit (16-slot) configuration and initial caps reserved.
    const oz::proc_env::StartupInfo* info = oz::proc_env::startup_info();
    bool cspace_ok = (info != nullptr &&
                      info->is_valid() &&
                      oz::rt::RootCSpace::root_size_bits() == 4 &&
                      oz::rt::RootCSpace::static_size_bits() == 4 &&
                      oz::rt::RootCSpace::capacity() == 16);
    if (cspace_ok) {
        for (std::uint32_t i = 0; i < info->num_caps; ++i) {
            if (!oz::rt::RootCSpace::is_used(info->caps[i].root_slot)) {
                cspace_ok = false;
                break;
            }
        }
    }
    if (cspace_ok) {
        pass_mask |= (1ULL << 2);
    }

    // Bit 3: String-based env::find() returns depth-4 CPtrs and enforces POLA.
    const oz::sys::CPtr stdout_cptr = oz::proc_env::find(oz::proc_env::names::STDOUT);
    const oz::sys::CPtr greet_cptr = oz::proc_env::find("data/greeting");
    const oz::sys::CPtr ram_cptr = oz::proc_env::find(oz::proc_env::names::RAM);
    const oz::sys::CPtr unauth_cptr = oz::proc_env::find("unauthorized");
    const bool find_ok = stdout_cptr.is_valid() &&
                         oz::decode_cptr(stdout_cptr.raw).depth == 4 &&
                         greet_cptr.is_valid() &&
                         oz::decode_cptr(greet_cptr.raw).depth == 4 &&
                         ram_cptr.is_null() &&
                         unauth_cptr.is_null();
    if (find_ok) {
        pass_mask |= (1ULL << 3);
    }

    // Bit 4: RootCSpace::alloc() works within [0..15] at depth 4, exhausts cleanly, and reclaims on drop.
    bool alloc_ok = (info != nullptr && info->num_caps < 16);
    if (alloc_ok) {
        oz::rt::OwnedCPtr held[16]{};
        std::size_t held_count = 0;
        while (held_count < 16) {
            auto r = oz::rt::RootCSpace::alloc();
            if (!r.is_ok()) {
                break;
            }
            const oz::DecodedCptr dec = oz::decode_cptr(r.value().cptr().raw);
            if (!dec.is_valid || dec.depth != 4 || dec.address >= 16) {
                alloc_ok = false;
                break;
            }
            held[held_count++] = std::move(r.value());
        }
        const std::size_t expected_free = 16 - info->num_caps;
        alloc_ok = alloc_ok &&
                   (held_count == expected_free) &&
                   !oz::rt::RootCSpace::alloc().is_ok();
        // held[] destructors reclaim all slots here.
    }
    if (alloc_ok) {
        auto r = oz::rt::RootCSpace::alloc();
        alloc_ok = r.is_ok();
    }
    if (alloc_ok) {
        pass_mask |= (1ULL << 4);
    }

    // Bit 5: Premapped 64 KiB heap supports malloc/calloc/realloc/new/delete and rejects >64 KiB cleanly.
    bool heap_ok = (info != nullptr && info->has_premapped_heap() && info->heap_size == 64ULL * 1024ULL);
    if (heap_ok) {
        auto* p = static_cast<std::uint8_t*>(malloc(128));
        auto* z = static_cast<std::uint8_t*>(calloc(16, 8));
        if (!p || !z) {
            heap_ok = false;
        } else {
            for (std::size_t i = 0; i < 128; ++i) {
                p[i] = static_cast<std::uint8_t>(i ^ 0x5AU);
                if (z[i] != 0) {
                    heap_ok = false;
                    break;
                }
            }
            auto* grown = static_cast<std::uint8_t*>(realloc(p, 512));
            if (!grown) {
                heap_ok = false;
                free(p);
            } else {
                for (std::size_t i = 0; i < 128; ++i) {
                    if (grown[i] != static_cast<std::uint8_t>(i ^ 0x5AU)) {
                        heap_ok = false;
                        break;
                    }
                }
                free(grown);
            }
            free(z);
        }

        auto* obj = new std::uint64_t(0xDEADBEEFCAFEBABEULL);
        heap_ok = heap_ok && (obj != nullptr && *obj == 0xDEADBEEFCAFEBABEULL);
        delete obj;

        // Without "ram", requests exceeding the 64 KiB premapped heap must return nullptr.
        void* too_big = malloc(256ULL * 1024ULL);
        heap_ok = heap_ok && (too_big == nullptr);
    }
    if (heap_ok) {
        pass_mask |= (1ULL << 5);
    }

    if (const oz::sys::CPtr res_notif = oz::proc_env::find("result_notif"); res_notif.is_valid()) {
        (void)oz::kproto::notif::signal(res_notif, pass_mask, 0);
    }
    return 0;
}
