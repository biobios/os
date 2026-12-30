#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/proc_env/startup_info.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::proc_env {

enum class HeapPolicy : std::uint8_t {
    None = 0,
    Premapped = 1,
    Dynamic = 2,
};

struct Manifest {
    static constexpr std::uint32_t MAGIC = 0x324D5A4FU; // "OZM2"
    static constexpr std::uint32_t VERSION = 2;
    static constexpr std::size_t MAX_NAME_LEN = 32;
    static constexpr std::size_t MAX_PROVIDES = 8;
    static constexpr std::size_t MAX_REQUIRES = 16;
    static constexpr std::uint32_t DEFAULT_STACK_SIZE = 16384;

    std::uint64_t initial_heap_size{0};
    std::uint32_t magic{MAGIC};
    std::uint32_t version{VERSION};
    std::uint32_t stack_size{DEFAULT_STACK_SIZE};
    std::uint8_t root_cnode_size_bits{rt::RootCSpace::DEFAULT_SIZE_BITS};
    HeapPolicy heap_policy{HeapPolicy::Premapped};
    std::uint8_t reserved[2]{};
    char provides[MAX_PROVIDES][MAX_NAME_LEN]{};
    char required[MAX_REQUIRES][MAX_NAME_LEN]{};

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return magic == MAGIC &&
               version == VERSION &&
               root_cnode_size_bits >= 1 &&
               root_cnode_size_bits <= MAX_CNODE_SIZE_BITS &&
               static_cast<std::uint8_t>(heap_policy) <= static_cast<std::uint8_t>(HeapPolicy::Dynamic);
    }

    [[nodiscard]] constexpr std::size_t provides_count() const noexcept {
        std::size_t count = 0;
        for (const auto& entry : provides) {
            if (entry[0] != '\0') {
                ++count;
            }
        }
        return count;
    }

    [[nodiscard]] constexpr std::size_t required_count() const noexcept {
        std::size_t count = 0;
        for (const auto& entry : required) {
            if (entry[0] != '\0') {
                ++count;
            }
        }
        return count;
    }

    [[nodiscard]] constexpr bool provides_name(const char* name) const noexcept {
        if (!name || name[0] == '\0') {
            return false;
        }
        for (const auto& entry : provides) {
            if (entry[0] != '\0' && detail::bounded_streq(entry, MAX_NAME_LEN, name)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool requires_name(const char* name) const noexcept {
        if (!name || name[0] == '\0') {
            return false;
        }
        for (const auto& entry : required) {
            if (entry[0] != '\0' && detail::bounded_streq(entry, MAX_NAME_LEN, name)) {
                return true;
            }
        }
        return false;
    }
};
static_assert(__is_trivially_copyable(Manifest));

} // namespace oz::proc_env

#define OZ_PROC_MANIFEST(...)                                                                     \
    [[gnu::section(".oz_manifest"), gnu::used]]                                                   \
    inline constexpr ::oz::proc_env::Manifest g_oz_proc_manifest = __VA_ARGS__

#define OZ_PROC_CNODE_AND_MANIFEST(BITS, ...)                                                     \
    OZ_ROOT_CNODE_BITS(BITS);                                                                     \
    OZ_PROC_MANIFEST(__VA_ARGS__);                                                                \
    static_assert(g_oz_proc_manifest.root_cnode_size_bits == static_cast<::std::uint8_t>(BITS),   \
                  "Manifest root_cnode_size_bits must match OZ_ROOT_CNODE_BITS(BITS)")
