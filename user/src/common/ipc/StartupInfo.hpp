#pragma once
#include <cstdint>
#include <cstddef>
#include "syscall.hpp"
#include "cap_handle.hpp"

namespace oz {

// ============================================================================
// 1. Process Manifest (Declared in ELF .oz_manifest section)
// ============================================================================
enum class ServiceId : std::uint32_t {
    NONE         = 0,
    CONSOLE      = 1 << 0,
    DISPLAY      = 1 << 1,
    WM           = 1 << 2,
    VFS_ROOT     = 1 << 3,
    BLOCK_DEV    = 1 << 4,
};

constexpr inline std::uint32_t operator|(ServiceId a, ServiceId b) {
    return static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b);
}
constexpr inline std::uint32_t operator|(std::uint32_t a, ServiceId b) {
    return a | static_cast<std::uint32_t>(b);
}
constexpr inline std::uint32_t operator&(std::uint32_t a, ServiceId b) {
    return a & static_cast<std::uint32_t>(b);
}

enum class DeviceRequirement : std::uint32_t {
    NONE         = 0,
    AHCI         = 1,
    XHCI         = 2,
    FRAMEBUFFER  = 3,
};

struct ProcessManifest {
    static constexpr std::uint32_t MAGIC = 0x464D5A4FULL; // 'OZMF'

    std::uint32_t magic{MAGIC};
    std::uint32_t version{1};
    
    // Service provide / require bitmasks
    std::uint32_t provides{0}; // Services provided (bitmask of ServiceId)
    std::uint32_t required{0}; // Services required (bitmask of ServiceId)

    // Device requirement (for DrivMan broker)
    DeviceRequirement device_needed{DeviceRequirement::NONE};

    // Special resource flags
    bool needs_untyped{false};     // Requires UntypedMemory (privileged)
    char default_data_dir[32]{};   // e.g. "data" or "system"

    constexpr bool provides_service(ServiceId id) const {
        return (provides & static_cast<std::uint32_t>(id)) != 0;
    }
    constexpr bool requires_service(ServiceId id) const {
        return (required & static_cast<std::uint32_t>(id)) != 0;
    }
};

#define OZ_MANIFEST(manifest_obj) \
    __attribute__((section(".oz_manifest"), used)) \
    const oz::ProcessManifest g_oz_manifest = manifest_obj;

// ============================================================================
// 2. Process Startup Info (Local Namespace passed at startup)
// ============================================================================
enum class CapRole : std::uint32_t {
    NONE         = 0,
    STDIN        = 1, // Standard input channel
    STDOUT       = 2, // Standard output channel
    STDERR       = 3, // Standard error channel
    ROOT_DIR     = 4, // Primary directory capability (root or sandboxed folder)
    DISPLAY      = 5, // Display Server channel
    WM           = 6, // Window Manager session channel
    UNTYPED      = 7, // UntypedMemory capability
    CUSTOM       = 8, // Named custom service / channel
    DRIVMAN      = 9, // Driver Manager Broker channel
};

enum class StartupNodeType : std::uint32_t {
    STREAM  = 0, // Byte stream channel (Pipe, Console, STDIN/STDOUT)
    FILE    = 1, // Dedicated VFS File Channel (RPC FileCmd)
    DIR     = 2, // Directory Channel
};

struct StartupCapEntry {
    std::uint32_t   slot{0};       // Slot ID in child's CSpace
    CapRole         role{CapRole::NONE};
    StartupNodeType type{StartupNodeType::STREAM};
    char            name[32]{};    // Logical name (e.g. "stdin", "/", "memo.txt")
};

struct ProcessStartupInfo {
    static constexpr std::uint32_t MAGIC = 0x49535A4FULL; // 'OZSI'
    static constexpr std::size_t MAX_CAPS = 16;
    static constexpr std::size_t MAX_ARGS = 16;
    static constexpr std::size_t ARG_BUF_SIZE = 512;

    std::uint32_t magic{MAGIC};
    std::uint32_t num_caps{0};
    StartupCapEntry caps[MAX_CAPS]{};

    // InitRD size (passed to VFS)
    std::size_t   initrd_size{0};

    // Command-line arguments
    std::uint32_t argc{0};
    std::uint32_t arg_buf_len{0};
    std::uint32_t arg_offsets[MAX_ARGS]{};
    char          arg_buf[ARG_BUF_SIZE]{};

    // Premapped heap fields
    std::uint64_t heap_base{0};
    std::uint64_t heap_size{0};

    bool has_premapped_heap() const { return heap_base != 0 && heap_size != 0; }
    bool has_cap(CapRole role) const { return find_slot(role) != 0; }

    // Helper: find slot by role
    std::uint32_t find_slot(CapRole role) const {
        for (std::size_t i = 0; i < num_caps; ++i) {
            if (caps[i].role == role) return caps[i].slot;
        }
        return 0; // INVALID_CAP_ID
    }

    // Helper: find slot by name
    std::uint32_t find_slot_by_name(const char* name_query) const {
        if (!name_query) return 0;
        for (std::size_t i = 0; i < num_caps; ++i) {
            const char* a = caps[i].name;
            const char* b = name_query;
            bool match = true;
            while (*a && *b) {
                if (*a++ != *b++) { match = false; break; }
            }
            if (match && *a == *b) return caps[i].slot;
        }
        return 0;
    }

    static constexpr std::uint32_t PREWIRED_SLOT_START = 10;
    static constexpr std::uint32_t PREWIRED_SLOT_END   = 63;
    std::uint32_t next_slot{PREWIRED_SLOT_START};

    // Helper: add capability to startup info
    bool add_cap(std::uint32_t slot, CapRole role, const char* name_str, StartupNodeType type = StartupNodeType::STREAM) {
        if (num_caps >= MAX_CAPS) return false;
        caps[num_caps].slot = slot;
        caps[num_caps].role = role;
        caps[num_caps].type = type;
        std::size_t i = 0;
        if (name_str) {
            for (; i < sizeof(caps[num_caps].name) - 1 && name_str[i] != '\0'; ++i) {
                caps[num_caps].name[i] = name_str[i];
            }
        }
        caps[num_caps].name[i] = '\0';
        num_caps++;
        if (slot >= next_slot && slot < PREWIRED_SLOT_END) {
            next_slot = slot + 1;
        }
        return true;
    }

    // Helper: allocate an unused slot in PREWIRED zone and add capability
    std::uint32_t alloc_and_add_cap(CapRole role, const char* name_str, StartupNodeType type = StartupNodeType::STREAM) {
        if (num_caps >= MAX_CAPS || next_slot > PREWIRED_SLOT_END) return 0;
        std::uint32_t slot = next_slot++;
        if (!add_cap(slot, role, name_str, type)) return 0;
        return slot;
    }

    // Helper: get argument by index
    const char* get_arg(std::size_t index) const {
        if (index >= argc || index >= MAX_ARGS) return nullptr;
        return &arg_buf[arg_offsets[index]];
    }

    // Helper: add argument
    bool add_arg(const char* str) {
        if (argc >= MAX_ARGS || !str) return false;
        std::size_t len = 0;
        while (str[len] != '\0') len++;

        if (arg_buf_len + len + 1 > ARG_BUF_SIZE) return false;

        arg_offsets[argc] = arg_buf_len;
        for (std::size_t i = 0; i < len; ++i) {
            arg_buf[arg_buf_len++] = str[i];
        }
        arg_buf[arg_buf_len++] = '\0';
        argc++;
        return true;
    }
};

// ============================================================================
// 3. Local Namespace runtime helper for client processes
// ============================================================================
class LocalNamespace {
private:
    static inline const ProcessStartupInfo* g_info{nullptr};

public:
    static void init(const ProcessStartupInfo* info) {
        if (info && info->magic == ProcessStartupInfo::MAGIC) {
            g_info = info;
        }
    }

    static const ProcessStartupInfo* get() {
        return g_info;
    }

    // 役割 (CapRole) または論理名から正規化 cptr を取得 (Root CNode: depth=12)
    // 未登録かつ fallback_slot が INVALID_SLOT の場合は CPTR_NULL (0) を返却
    static std::uint64_t get_cptr(CapRole role, std::uint32_t fallback_slot = CSpaceSlotAllocator::INVALID_SLOT) {
        if (!g_info) {
            return (fallback_slot != CSpaceSlotAllocator::INVALID_SLOT) ? encode_cptr(fallback_slot, 12) : CPTR_NULL;
        }
        std::uint32_t slot = g_info->find_slot(role);
        if (slot != 0) {
            return encode_cptr(slot, 12);
        }
        return (fallback_slot != CSpaceSlotAllocator::INVALID_SLOT) ? encode_cptr(fallback_slot, 12) : CPTR_NULL;
    }

    static std::uint64_t get_cptr(const char* name, std::uint32_t fallback_slot = CSpaceSlotAllocator::INVALID_SLOT) {
        if (!g_info || !name) {
            return (fallback_slot != CSpaceSlotAllocator::INVALID_SLOT) ? encode_cptr(fallback_slot, 12) : CPTR_NULL;
        }
        std::uint32_t slot = g_info->find_slot_by_name(name);
        if (slot != 0) {
            return encode_cptr(slot, 12);
        }
        return (fallback_slot != CSpaceSlotAllocator::INVALID_SLOT) ? encode_cptr(fallback_slot, 12) : CPTR_NULL;
    }

    // 型安全ハンドルの取得 (デフォルトは非所有・借用ハンドル)
    static EndpointHandle get_endpoint(CapRole role) {
        return EndpointHandle::borrow(get_cptr(role));
    }

    static EndpointHandle get_endpoint(const char* name) {
        return EndpointHandle::borrow(get_cptr(name));
    }

    static UntypedHandle get_untyped() {
        return UntypedHandle::borrow(get_cptr(CapRole::UNTYPED, CAP_UNTYPED));
    }

    // 所有権の奪取 (以降プロセスローカルで排他管理する場合)
    static EndpointHandle take_endpoint(const char* name) {
        auto cptr = get_cptr(name);
        return cptr != CPTR_NULL ? EndpointHandle::own(cptr) : EndpointHandle{};
    }

    static StartupNodeType get_cap_type(std::uint32_t slot) {
        if (!g_info) return StartupNodeType::STREAM;
        for (std::size_t i = 0; i < g_info->num_caps; ++i) {
            if (g_info->caps[i].slot == slot) return g_info->caps[i].type;
        }
        return StartupNodeType::STREAM;
    }

    static StartupNodeType get_cap_type(CapRole role) {
        if (!g_info) return StartupNodeType::STREAM;
        for (std::size_t i = 0; i < g_info->num_caps; ++i) {
            if (g_info->caps[i].role == role) return g_info->caps[i].type;
        }
        return StartupNodeType::STREAM;
    }

    static StartupNodeType get_cap_type(const char* name) {
        if (!g_info || !name) return StartupNodeType::STREAM;
        for (std::size_t i = 0; i < g_info->num_caps; ++i) {
            const char* a = g_info->caps[i].name;
            const char* b = name;
            bool match = true;
            while (*a && *b) {
                if (*a++ != *b++) { match = false; break; }
            }
            if (match && *a == *b) return g_info->caps[i].type;
        }
        return StartupNodeType::STREAM;
    }

    // 既存互換用
    static std::uint32_t get_cap(CapRole role, std::uint32_t fallback = 0) {
        if (!g_info) return fallback;
        std::uint32_t slot = g_info->find_slot(role);
        return (slot != 0) ? slot : fallback;
    }

    static std::uint32_t get_cap(const char* name, std::uint32_t fallback = 0) {
        if (!g_info) return fallback;
        std::uint32_t slot = g_info->find_slot_by_name(name);
        return (slot != 0) ? slot : fallback;
    }

    static const StartupCapEntry* get_cap_entry(CapRole role) {
        if (!g_info) return nullptr;
        for (std::size_t i = 0; i < g_info->num_caps; ++i) {
            if (g_info->caps[i].role == role) return &g_info->caps[i];
        }
        return nullptr;
    }

    static const StartupCapEntry* get_cap_entry(const char* name) {
        if (!g_info || !name) return nullptr;
        for (std::size_t i = 0; i < g_info->num_caps; ++i) {
            const char* a = g_info->caps[i].name;
            const char* b = name;
            bool match = true;
            while (*a && *b) {
                if (*a++ != *b++) { match = false; break; }
            }
            if (match && *a == *b) return &g_info->caps[i];
        }
        return nullptr;
    }

    static std::uint32_t get_argc() {
        return g_info ? g_info->argc : 0;
    }

    static const char* get_argv(std::size_t index) {
        return g_info ? g_info->get_arg(index) : nullptr;
    }
};

} // namespace oz

extern "C" void sys_exit(int status);

// ============================================================================
// 4. Standard entry point function for capability-aware processes
//    Implemented by user processes (separated CRT in crt0.cpp)
// ============================================================================
extern "C" void oz_main(const oz::ProcessStartupInfo* info);

