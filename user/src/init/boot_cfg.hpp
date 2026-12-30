#pragma once

#include <cstddef>
#include <cstdint>

namespace oz::init {

inline constexpr std::size_t MAX_BOOT_SERVICES = 16;
inline constexpr std::size_t MAX_SERVICE_CAPS = 24;
inline constexpr std::size_t MAX_NAME_LEN = 32;
inline constexpr std::size_t MAX_PATH_LEN = 64;

enum class SchedRoleSpec : std::uint8_t {
    None = 0,
    Host = 1,
    UxSeat = 2,
    Workload = 3,
};

struct CapSpec {
    char dest_name[MAX_NAME_LEN]{};
    char src_token[MAX_NAME_LEN]{};
};

struct BootServiceEntry {
    std::uint64_t mem_quota{0};
    CapSpec caps[MAX_SERVICE_CAPS]{};
    char name[MAX_NAME_LEN]{};
    char binary[MAX_PATH_LEN]{};
    std::uint32_t cap_count{0};
    SchedRoleSpec sched_role{SchedRoleSpec::None};
    bool ready_sync{false};
    std::uint8_t pad[2]{};
};

struct BootConfig {
    BootServiceEntry services[MAX_BOOT_SERVICES]{};
    std::size_t service_count{0};
};

struct BootCfgParseError {
    std::size_t line{0};
    const char* reason{nullptr};
};

[[nodiscard]] bool parse_boot_cfg(const char* data,
                                  std::size_t size,
                                  BootConfig& out,
                                  BootCfgParseError* err = nullptr) noexcept;

} // namespace oz::init
