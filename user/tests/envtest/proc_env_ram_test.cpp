#include <oz/Cptr.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/rt/rt.hpp>
#include <cstddef>
#include <cstdint>

OZ_PROC_CNODE_AND_MANIFEST(6, (oz::proc_env::Manifest{
    .initial_heap_size = 0,
    .magic = oz::proc_env::Manifest::MAGIC,
    .version = oz::proc_env::Manifest::VERSION,
    .stack_size = 16384,
    .root_cnode_size_bits = 6,
    .heap_policy = oz::proc_env::HeapPolicy::Dynamic,
    .reserved = {},
    .provides = {},
    .required = {"ram", "result_notif"},
}));

namespace {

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
    const oz::proc_env::StartupInfo* info = oz::proc_env::startup_info();
    const bool hybrid_mode = (argc >= 2 && argv != nullptr && streq(argv[1], "--hybrid"));

    // Bit 0: StartupInfo heap mode matches requested test mode.
    const bool mode_ok = (info != nullptr && info->is_valid() &&
                          (hybrid_mode ? info->has_premapped_heap() : !info->has_premapped_heap()));
    if (mode_ok) {
        pass_mask |= (1ULL << 0);
    }

    // Bit 1: 6-bit (64-slot) RootCSpace and valid depth-6 "ram" capability.
    const oz::sys::CPtr ram_cptr = oz::proc_env::find(oz::proc_env::names::RAM);
    const bool cspace_ok = (oz::rt::RootCSpace::root_size_bits() == 6 &&
                            oz::rt::RootCSpace::static_size_bits() == 6 &&
                            oz::rt::RootCSpace::capacity() == 64 &&
                            ram_cptr.is_valid() &&
                            oz::decode_cptr(ram_cptr.raw).depth == 6);
    if (cspace_ok) {
        pass_mask |= (1ULL << 1);
    }

    // Bit 2: Small + >96 KiB allocations succeed (exercising pure "ram" or premapped->ram fallback).
    bool heap_ok = true;
    auto* small_buf = static_cast<std::uint8_t*>(calloc(64, 4));
    if (!small_buf) {
        heap_ok = false;
    } else {
        for (std::size_t i = 0; i < 256; ++i) {
            if (small_buf[i] != 0) {
                heap_ok = false;
                break;
            }
            small_buf[i] = static_cast<std::uint8_t>((i + 17) & 0xFFU);
        }
    }

    constexpr std::size_t BIG_SIZE = 112ULL * 1024ULL;
    auto* big_buf = static_cast<std::uint8_t*>(malloc(BIG_SIZE));
    if (!big_buf) {
        heap_ok = false;
    } else {
        for (std::size_t i = 0; i < BIG_SIZE; ++i) {
            big_buf[i] = static_cast<std::uint8_t>((i * 13 + 5) & 0xFFU);
        }
        for (std::size_t i = 0; i < BIG_SIZE; ++i) {
            if (big_buf[i] != static_cast<std::uint8_t>((i * 13 + 5) & 0xFFU)) {
                heap_ok = false;
                break;
            }
        }
    }

    if (small_buf) {
        auto* grown = static_cast<std::uint8_t*>(realloc(small_buf, 1024));
        if (!grown) {
            heap_ok = false;
            free(small_buf);
        } else {
            for (std::size_t i = 0; i < 256; ++i) {
                if (grown[i] != static_cast<std::uint8_t>((i + 17) & 0xFFU)) {
                    heap_ok = false;
                    break;
                }
            }
            free(grown);
        }
    }
    free(big_buf);

    auto* boxed = new std::uint64_t(0x0123456789ABCDEFULL);
    heap_ok = heap_ok && (boxed != nullptr && *boxed == 0x0123456789ABCDEFULL);
    delete boxed;

    if (heap_ok) {
        pass_mask |= (1ULL << 2);
    }

    if (const oz::sys::CPtr res_notif = oz::proc_env::find("result_notif"); res_notif.is_valid()) {
        (void)oz::kproto::notif::signal(res_notif, pass_mask, 0);
    }
    return 42;
}
