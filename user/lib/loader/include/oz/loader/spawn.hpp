#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::loader {

struct InitialCap {
    const char* name{nullptr};
    sys::CPtr src{sys::CPTR_NULL};
    CapRights rights{CapRights::ALL};
    std::uint32_t flags{0};
};

struct SpawnConfig {
    sys::CPtr ram{sys::CPTR_NULL};
    sys::CPtr self_vspace{sys::CPTR_NULL};
    sys::CPtr existing_vspace{sys::CPTR_NULL};
    std::uint64_t staging_vaddr{0x550000000000ULL};
    std::uint64_t premapped_heap_size{0};
    std::uint64_t premapped_heap_vaddr{0x008000000000ULL};
    sys::CPtr exit_notif{sys::CPTR_NULL};
    const InitialCap* caps{nullptr};
    std::size_t cap_count{0};
    const char* const* argv{nullptr};
    std::size_t argc{0};
    std::uint32_t stack_size{0};
    std::uint8_t root_cnode_size_bits{0};
    bool grant_self_cnode{true};
    bool grant_self_tcb{true};
    bool grant_self_vspace{true};
};

struct SpawnedProcess {
    rt::OwnedCPtr cspace{};
    rt::OwnedCPtr vspace{};
    rt::OwnedCPtr tcb{};
    std::uint64_t entry_point{0};
    std::uint64_t stack_top{0};
    std::uint64_t heap_base{0};
    std::uint64_t heap_size{0};
    std::uint8_t root_cnode_size_bits{0};
    std::uint8_t pad[7]{};
};

[[nodiscard]] Result<SpawnedProcess> spawn_process(const SpawnConfig& cfg,
                                                   const std::uint8_t* elf_data,
                                                   std::size_t elf_size) noexcept;

} // namespace oz::loader
