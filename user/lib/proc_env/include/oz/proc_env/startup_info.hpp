#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::proc_env {

namespace names {

inline constexpr const char* SELF_VSPACE = "self/vspace";
inline constexpr const char* SELF_CNODE = "self/cnode";
inline constexpr const char* SELF_TCB = "self/tcb";
inline constexpr const char* EXIT_NOTIF = "exit_notif";
inline constexpr const char* RAM = "ram";
inline constexpr const char* STDIN = "stdin";
inline constexpr const char* STDOUT = "stdout";
inline constexpr const char* STDERR = "stderr";
inline constexpr const char* SVC_MEMMAN = "svc/memman";

} // namespace names

namespace detail {

[[nodiscard]] constexpr bool bounded_streq(const char* fixed_buf,
                                           std::size_t buf_cap,
                                           const char* query) noexcept {
    if (!fixed_buf || !query) {
        return false;
    }
    for (std::size_t i = 0; i < buf_cap; ++i) {
        const char a = fixed_buf[i];
        const char b = query[i];
        if (a != b) {
            return false;
        }
        if (a == '\0') {
            return true;
        }
    }
    return false; // fixed_buf was not null-terminated within buf_cap
}

} // namespace detail

struct CapEntry {
    char name[32]{};
    std::uint32_t root_slot{0};
    std::uint32_t flags{0};
};
static_assert(__is_trivially_copyable(CapEntry));
static_assert(sizeof(CapEntry) == 40);

struct StartupInfo {
    static constexpr std::uint32_t MAGIC = 0x32535A4FU; // "OZS2"
    static constexpr std::uint32_t VERSION = 2;
    static constexpr std::size_t MAX_CAPS = 32;
    static constexpr std::size_t MAX_ARGS = 16;
    static constexpr std::size_t ARG_BUF_SIZE = 512;

    std::uint64_t heap_base{0};
    std::uint64_t heap_size{0};
    std::uint32_t magic{MAGIC};
    std::uint32_t version{VERSION};
    std::uint32_t num_caps{0};
    std::uint32_t argc{0};
    std::uint32_t arg_buf_len{0};
    std::uint8_t root_cnode_size_bits{rt::RootCSpace::DEFAULT_SIZE_BITS};
    std::uint8_t reserved[3]{};
    std::uint32_t arg_offsets[MAX_ARGS]{};
    CapEntry caps[MAX_CAPS]{};
    char arg_buf[ARG_BUF_SIZE]{};

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return magic == MAGIC &&
               version == VERSION &&
               root_cnode_size_bits >= 1 &&
               root_cnode_size_bits <= MAX_CNODE_SIZE_BITS &&
               num_caps <= MAX_CAPS &&
               argc <= MAX_ARGS &&
               arg_buf_len <= ARG_BUF_SIZE;
    }

    [[nodiscard]] constexpr bool has_premapped_heap() const noexcept {
        return heap_base != 0 && heap_size != 0;
    }

    [[nodiscard]] constexpr const CapEntry* find_entry(const char* name) const noexcept {
        if (!name || name[0] == '\0' || num_caps > MAX_CAPS) {
            return nullptr;
        }
        for (std::uint32_t i = 0; i < num_caps; ++i) {
            if (detail::bounded_streq(caps[i].name, sizeof(caps[i].name), name)) {
                return &caps[i];
            }
        }
        return nullptr;
    }

    [[nodiscard]] constexpr bool has_cap(const char* name) const noexcept {
        return find_entry(name) != nullptr;
    }

    [[nodiscard]] bool add_cap(const char* name, std::uint32_t root_slot, std::uint32_t flags = 0) noexcept {
        if (!name || name[0] == '\0' || num_caps >= MAX_CAPS) {
            return false;
        }
        if (find_entry(name) != nullptr) {
            return false;
        }

        std::size_t len = 0;
        while (len < sizeof(CapEntry::name) && name[len] != '\0') {
            ++len;
        }
        if (len >= sizeof(CapEntry::name)) {
            return false;
        }

        CapEntry& entry = caps[num_caps];
        for (std::size_t i = 0; i < len; ++i) {
            entry.name[i] = name[i];
        }
        entry.name[len] = '\0';
        entry.root_slot = root_slot;
        entry.flags = flags;
        ++num_caps;
        return true;
    }

    [[nodiscard]] bool add_arg(const char* str) noexcept {
        if (!str || argc >= MAX_ARGS) {
            return false;
        }
        std::size_t len = 0;
        while (str[len] != '\0') {
            ++len;
        }
        if (len + 1 > ARG_BUF_SIZE - arg_buf_len) {
            return false;
        }

        arg_offsets[argc] = arg_buf_len;
        for (std::size_t i = 0; i < len; ++i) {
            arg_buf[arg_buf_len++] = str[i];
        }
        arg_buf[arg_buf_len++] = '\0';
        ++argc;
        return true;
    }

    [[nodiscard]] constexpr const char* get_arg(std::size_t index) const noexcept {
        if (index >= argc || index >= MAX_ARGS) {
            return nullptr;
        }
        const std::uint32_t off = arg_offsets[index];
        if (off >= arg_buf_len || arg_buf_len > ARG_BUF_SIZE) {
            return nullptr;
        }
        return &arg_buf[off];
    }
};
static_assert(__is_trivially_copyable(StartupInfo));
static_assert(sizeof(StartupInfo) + 64 <= 4096);

} // namespace oz::proc_env
