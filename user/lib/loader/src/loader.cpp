#include <oz/loader/loader.hpp>
#include <oz/Cptr.hpp>
#include <oz/ELF.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/kproto/vspace.hpp>
#include <oz/proc_env/startup_info.hpp>
#include <oz/rt/heap.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstring>
#include <new>
#include <utility>

namespace oz::loader {
namespace {

constexpr std::size_t PAGE_SIZE = 4096;
constexpr std::uint64_t STACK_TOP_VADDR = 0x700000000000ULL;
constexpr std::size_t MIN_STACK_SIZE = 8192;
constexpr std::size_t MAX_CHILD_PTS = 64;

[[nodiscard]] std::uint64_t align_up_page(std::uint64_t value) noexcept {
    constexpr std::uint64_t MASK = PAGE_SIZE - 1;
    if (value > ~std::uint64_t{0} - MASK) {
        return 0;
    }
    return (value + MASK) & ~MASK;
}

[[nodiscard]] bool streq_exact(const char* a, const char* b) noexcept {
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

[[nodiscard]] bool tar_entry_name_matches(const char* tar_name,
                                          std::size_t name_field_len,
                                          const char* query) noexcept {
    if (!tar_name || !query || query[0] == '\0') {
        return false;
    }
    std::size_t i = 0;
    while (i < name_field_len && query[i] != '\0') {
        if (tar_name[i] != query[i]) {
            return false;
        }
        ++i;
    }
    if (query[i] != '\0') {
        return false;
    }
    return i == name_field_len || tar_name[i] == '\0';
}

struct PtCacheNode {
    std::uint64_t va_prefix{0};
    rt::OwnedCPtr pt{};
    std::uint8_t level{0};
    bool valid{false};
    std::uint8_t pad[6]{};
};

class StagingMapper {
public:
    StagingMapper(sys::CPtr self_vspace, sys::CPtr ram, std::uint64_t staging_vaddr) noexcept
        : self_vspace_(self_vspace),
          ram_(ram),
          staging_vaddr_(staging_vaddr),
          pml4_idx_((staging_vaddr >> 39) & 0x1FFULL),
          pdpt_idx_((staging_vaddr >> 30) & 0x1FFULL),
          pd_idx_((staging_vaddr >> 21) & 0x1FFULL),
          pt_idx_((staging_vaddr >> 12) & 0x1FFULL) {}

    StagingMapper(const StagingMapper&) = delete;
    StagingMapper& operator=(const StagingMapper&) = delete;

    ~StagingMapper() noexcept {
        unmap_page();
        if (mapped_l1_) {
            (void)kproto::vspace::unmap(l2_.cptr(), pd_idx_);
        }
        if (mapped_l2_) {
            (void)kproto::vspace::unmap(l3_.cptr(), pdpt_idx_);
        }
        if (mapped_l3_) {
            (void)kproto::vspace::unmap(self_vspace_, pml4_idx_);
        }
    }

    [[nodiscard]] Result<void> init() noexcept {
        if (self_vspace_.is_null() || ram_.is_null() || (staging_vaddr_ & (PAGE_SIZE - 1)) != 0) {
            return OzError::InvalidArgument;
        }
        auto l3_res = rt::RootCSpace::alloc();
        auto l2_res = rt::RootCSpace::alloc();
        auto l1_res = rt::RootCSpace::alloc();
        if (!l3_res.is_ok() || !l2_res.is_ok() || !l1_res.is_ok()) {
            return OzError::OutOfSlots;
        }
        l3_ = std::move(l3_res.value());
        l2_ = std::move(l2_res.value());
        l1_ = std::move(l1_res.value());

        if (auto r = kproto::ram::retype(ram_, CapType::PageTable, 3, l3_.cptr()); !r.is_ok()) {
            return r.error();
        }
        if (auto r = kproto::ram::retype(ram_, CapType::PageTable, 2, l2_.cptr()); !r.is_ok()) {
            return r.error();
        }
        if (auto r = kproto::ram::retype(ram_, CapType::PageTable, 1, l1_.cptr()); !r.is_ok()) {
            return r.error();
        }

        if (auto r = kproto::vspace::map_table(self_vspace_, pml4_idx_, l3_.cptr()); !r.is_ok()) {
            return r.error();
        }
        mapped_l3_ = true;

        if (auto r = kproto::vspace::map_table(l3_.cptr(), pdpt_idx_, l2_.cptr()); !r.is_ok()) {
            return r.error();
        }
        mapped_l2_ = true;

        if (auto r = kproto::vspace::map_table(l2_.cptr(), pd_idx_, l1_.cptr()); !r.is_ok()) {
            return r.error();
        }
        mapped_l1_ = true;
        return {};
    }

    [[nodiscard]] Result<void> map_page(sys::CPtr frame, std::uint64_t page_offset = 0) noexcept {
        unmap_page();
        if (auto r = kproto::vspace::map_frame(
                l1_.cptr(), pt_idx_, frame, MapFrameFlags::WRITABLE, page_offset);
            !r.is_ok()) {
            return r.error();
        }
        mapped_leaf_ = true;
        return {};
    }

    void unmap_page() noexcept {
        if (mapped_leaf_) {
            (void)kproto::vspace::unmap(l1_.cptr(), pt_idx_);
            mapped_leaf_ = false;
        }
    }

    [[nodiscard]] std::uint8_t* ptr() const noexcept {
        return reinterpret_cast<std::uint8_t*>(staging_vaddr_);
    }

private:
    sys::CPtr self_vspace_{sys::CPTR_NULL};
    sys::CPtr ram_{sys::CPTR_NULL};
    std::uint64_t staging_vaddr_{0};
    std::uint64_t pml4_idx_{0};
    std::uint64_t pdpt_idx_{0};
    std::uint64_t pd_idx_{0};
    std::uint64_t pt_idx_{0};
    rt::OwnedCPtr l3_{};
    rt::OwnedCPtr l2_{};
    rt::OwnedCPtr l1_{};
    bool mapped_l3_{false};
    bool mapped_l2_{false};
    bool mapped_l1_{false};
    bool mapped_leaf_{false};
    [[maybe_unused]] std::uint8_t pad_[4]{};
};

class ChildVSpaceMapper {
public:
    ChildVSpaceMapper(sys::CPtr child_vspace, sys::CPtr ram, PtCacheNode* cache) noexcept
        : child_vspace_(child_vspace), ram_(ram), cache_(cache) {}

    ChildVSpaceMapper(const ChildVSpaceMapper&) = delete;
    ChildVSpaceMapper& operator=(const ChildVSpaceMapper&) = delete;

    // On destruction, OwnedCPtr slots in parent are deleted while kernel CDT
    // reparents PtTableShadow entries to ram_, keeping child_vspace_ intact.
    ~ChildVSpaceMapper() noexcept = default;

    [[nodiscard]] Result<void> map_page(std::uint64_t vaddr,
                                        sys::CPtr frame,
                                        std::uint64_t page_offset,
                                        std::uint64_t flags) noexcept {
        auto l1_res = ensure_l1_pt(vaddr);
        if (!l1_res.is_ok()) {
            return l1_res.error();
        }
        const std::uint64_t pt_idx = (vaddr >> 12) & 0x1FFULL;
        return kproto::vspace::map_frame(l1_res.value(), pt_idx, frame, flags, page_offset);
    }

private:
    [[nodiscard]] sys::CPtr lookup(std::uint8_t level, std::uint64_t va_prefix) const noexcept {
        for (std::size_t i = 0; i < MAX_CHILD_PTS; ++i) {
            if (cache_[i].valid && cache_[i].level == level && cache_[i].va_prefix == va_prefix) {
                return cache_[i].pt.cptr();
            }
        }
        return sys::CPTR_NULL;
    }

    [[nodiscard]] Result<sys::CPtr> ensure_level(sys::CPtr parent_pt,
                                                 std::uint64_t parent_idx,
                                                 std::uint8_t level,
                                                 std::uint64_t va_prefix) noexcept {
        if (const sys::CPtr cached = lookup(level, va_prefix); cached.is_valid()) {
            return cached;
        }
        PtCacheNode* free_node = nullptr;
        for (std::size_t i = 0; i < MAX_CHILD_PTS; ++i) {
            if (!cache_[i].valid) {
                free_node = &cache_[i];
                break;
            }
        }
        if (!free_node) {
            return OzError::OutOfSlots;
        }

        auto slot_res = rt::RootCSpace::alloc();
        if (!slot_res.is_ok()) {
            return slot_res.error();
        }
        rt::OwnedCPtr pt = std::move(slot_res.value());

        if (auto r = kproto::ram::retype(ram_, CapType::PageTable, level, pt.cptr()); !r.is_ok()) {
            return r.error();
        }
        if (auto r = kproto::vspace::map_table(parent_pt, parent_idx, pt.cptr()); !r.is_ok()) {
            return r.error();
        }

        free_node->va_prefix = va_prefix;
        free_node->pt = std::move(pt);
        free_node->level = level;
        free_node->valid = true;
        return free_node->pt.cptr();
    }

    [[nodiscard]] Result<sys::CPtr> ensure_l1_pt(std::uint64_t vaddr) noexcept {
        const std::uint64_t pml4_idx = (vaddr >> 39) & 0x1FFULL;
        const std::uint64_t pdpt_idx = (vaddr >> 30) & 0x1FFULL;
        const std::uint64_t pd_idx = (vaddr >> 21) & 0x1FFULL;

        auto l3 = ensure_level(child_vspace_, pml4_idx, 3, pml4_idx);
        if (!l3.is_ok()) {
            return l3.error();
        }
        const std::uint64_t pd_prefix = (pml4_idx << 9) | pdpt_idx;
        auto l2 = ensure_level(l3.value(), pdpt_idx, 2, pd_prefix);
        if (!l2.is_ok()) {
            return l2.error();
        }
        const std::uint64_t pt_prefix = (pd_prefix << 9) | pd_idx;
        return ensure_level(l2.value(), pd_idx, 1, pt_prefix);
    }

    sys::CPtr child_vspace_{sys::CPTR_NULL};
    sys::CPtr ram_{sys::CPTR_NULL};
    PtCacheNode* cache_{nullptr};
};

[[nodiscard]] Result<void> validate_elf(const std::uint8_t* elf_data,
                                        std::size_t elf_size,
                                        const elf::Elf64_Ehdr*& out_ehdr) noexcept {
    if (!elf_data || elf_size < sizeof(elf::Elf64_Ehdr)) {
        return OzError::InvalidArgument;
    }
    const auto* ehdr = reinterpret_cast<const elf::Elf64_Ehdr*>(elf_data);
    if (!elf::isValidElf(ehdr)) {
        return OzError::InvalidArgument;
    }
    if (ehdr->e_phentsize < sizeof(elf::Elf64_Phdr) || ehdr->e_phnum == 0) {
        return OzError::InvalidArgument;
    }
    const std::uint64_t ph_table_size = static_cast<std::uint64_t>(ehdr->e_phnum) * ehdr->e_phentsize;
    if (ehdr->e_phoff > elf_size || ph_table_size > elf_size - ehdr->e_phoff) {
        return OzError::InvalidArgument;
    }

    for (std::uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        const auto* ph = reinterpret_cast<const elf::Elf64_Phdr*>(
            elf_data + ehdr->e_phoff + (static_cast<std::uint64_t>(i) * ehdr->e_phentsize));
        if (ph->p_type != elf::PT_LOAD) {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz) {
            return OzError::InvalidArgument;
        }
        if (ph->p_offset > elf_size || ph->p_filesz > elf_size - ph->p_offset) {
            return OzError::InvalidArgument;
        }
        if (ph->p_vaddr + ph->p_memsz < ph->p_vaddr) {
            return OzError::InvalidArgument;
        }
    }

    out_ehdr = ehdr;
    return {};
}

[[nodiscard]] Result<void> insert_child_cap(sys::CPtr child_cspace,
                                            std::uint8_t child_bits,
                                            std::uint32_t& next_slot,
                                            std::uint32_t slot_limit,
                                            proc_env::StartupInfo& startup_info,
                                            const char* name,
                                            sys::CPtr src,
                                            CapRights rights,
                                            std::uint32_t flags = 0) noexcept {
    if (next_slot >= slot_limit) {
        return OzError::OutOfSlots;
    }
    const std::uint32_t slot = next_slot++;
    const sys::CPtr dest{oz::compose_cptr(
        child_cspace.raw, slot, child_bits, rt::RootCSpace::root_size_bits())};
    if (dest.is_null()) {
        return OzError::InvalidCptr;
    }
    if (auto r = kproto::cnode::copy(sys::CPTR_ROOT, dest, src, rights); !r.is_ok()) {
        return r.error();
    }
    if (!startup_info.add_cap(name, slot, flags)) {
        return OzError::OutOfSlots;
    }
    return {};
}

} // namespace

TarFile tar_find_file(const std::uint8_t* tar_ptr,
                      std::size_t tar_size,
                      const char* filename) noexcept {
    if (!tar_ptr || tar_size < 512 || !filename || filename[0] == '\0') {
        return {};
    }

    std::size_t offset = 0;
    while (offset + 512 <= tar_size) {
        const char* name = reinterpret_cast<const char*>(tar_ptr + offset);
        if (name[0] == '\0') {
            break;
        }

        const char* size_str = reinterpret_cast<const char*>(tar_ptr + offset + 124);
        std::size_t file_size = 0;
        for (int i = 0; i < 11; ++i) {
            if (size_str[i] >= '0' && size_str[i] <= '7') {
                const std::size_t digit = static_cast<std::size_t>(size_str[i] - '0');
                if (file_size > (~std::size_t{0} - digit) / 8) {
                    return {};
                }
                file_size = (file_size * 8) + digit;
            }
        }

        const std::size_t avail = tar_size - (offset + 512);
        if (file_size > avail) {
            return {};
        }

        if (tar_entry_name_matches(name, 100, filename)) {
            return TarFile{tar_ptr + offset + 512, file_size};
        }

        if (file_size > ~std::size_t{0} - 511) {
            return {};
        }
        const std::size_t aligned_size = (file_size + 511) & ~std::size_t{511};
        if (aligned_size > avail) {
            return {};
        }
        offset += 512 + aligned_size;
    }

    return {};
}

bool parse_manifest(const std::uint8_t* elf_data,
                    std::size_t elf_size,
                    proc_env::Manifest& out_manifest) noexcept {
    if (!elf_data || elf_size < sizeof(elf::Elf64_Ehdr)) {
        return false;
    }
    const auto* ehdr = reinterpret_cast<const elf::Elf64_Ehdr*>(elf_data);
    if (!elf::isValidElf(ehdr)) {
        return false;
    }
    if (ehdr->e_shoff == 0 || ehdr->e_shnum == 0 || ehdr->e_shstrndx >= ehdr->e_shnum) {
        return false;
    }
    if (ehdr->e_shentsize < sizeof(elf::Elf64_Shdr)) {
        return false;
    }
    const std::uint64_t sh_table_size = static_cast<std::uint64_t>(ehdr->e_shnum) * ehdr->e_shentsize;
    if (ehdr->e_shoff > elf_size || sh_table_size > elf_size - ehdr->e_shoff) {
        return false;
    }

    const auto* strtab_shdr = reinterpret_cast<const elf::Elf64_Shdr*>(
        elf_data + ehdr->e_shoff + (static_cast<std::uint64_t>(ehdr->e_shstrndx) * ehdr->e_shentsize));
    if (strtab_shdr->sh_offset > elf_size || strtab_shdr->sh_size > elf_size - strtab_shdr->sh_offset) {
        return false;
    }
    const char* strtab = reinterpret_cast<const char*>(elf_data + strtab_shdr->sh_offset);

    for (std::uint16_t i = 0; i < ehdr->e_shnum; ++i) {
        const auto* shdr = reinterpret_cast<const elf::Elf64_Shdr*>(
            elf_data + ehdr->e_shoff + (static_cast<std::uint64_t>(i) * ehdr->e_shentsize));
        if (shdr->sh_name >= strtab_shdr->sh_size) {
            continue;
        }
        const std::size_t max_name = static_cast<std::size_t>(strtab_shdr->sh_size - shdr->sh_name);
        if (max_name < 13) {
            continue;
        }
        if (!streq_exact(strtab + shdr->sh_name, ".oz_manifest")) {
            continue;
        }
        if (shdr->sh_size < sizeof(proc_env::Manifest)) {
            return false;
        }
        if (shdr->sh_offset > elf_size || sizeof(proc_env::Manifest) > elf_size - shdr->sh_offset) {
            return false;
        }
        proc_env::Manifest candidate{};
        std::memcpy(&candidate, elf_data + shdr->sh_offset, sizeof(candidate));
        if (!candidate.is_valid()) {
            return false;
        }
        out_manifest = candidate;
        return true;
    }
    return false;
}

Result<SpawnedProcess> spawn_process(const SpawnConfig& cfg,
                                     const std::uint8_t* elf_data,
                                     std::size_t elf_size) noexcept {
    if (cfg.ram.is_null() || cfg.self_vspace.is_null()) {
        return OzError::InvalidCptr;
    }
    if (cfg.cap_count > 0 && !cfg.caps) {
        return OzError::InvalidArgument;
    }
    if (cfg.argc > 0 && !cfg.argv) {
        return OzError::InvalidArgument;
    }

    const elf::Elf64_Ehdr* ehdr = nullptr;
    if (auto r = validate_elf(elf_data, elf_size, ehdr); !r.is_ok()) {
        return r.error();
    }

    struct SpawnWorkspace {
        proc_env::Manifest manifest{};
        proc_env::StartupInfo startup_info{};
        PtCacheNode child_pts[MAX_CHILD_PTS]{};
    };

    struct WorkspaceGuard {
        SpawnWorkspace* ptr{nullptr};
        ~WorkspaceGuard() noexcept {
            if (ptr) {
                ptr->~SpawnWorkspace();
                free(ptr);
            }
        }
    };

    auto* ws_raw = static_cast<SpawnWorkspace*>(malloc(sizeof(SpawnWorkspace)));
    if (!ws_raw) {
        return OzError::OutOfMemory;
    }
    WorkspaceGuard ws_guard{new (ws_raw) SpawnWorkspace{}};
    SpawnWorkspace& ws = *ws_guard.ptr;

    const bool has_manifest = parse_manifest(elf_data, elf_size, ws.manifest);

    std::uint8_t child_bits = cfg.root_cnode_size_bits;
    if (child_bits == 0) {
        child_bits = has_manifest ? ws.manifest.root_cnode_size_bits
                                  : rt::RootCSpace::DEFAULT_SIZE_BITS;
    }
    if (child_bits == 0 || child_bits > MAX_CNODE_SIZE_BITS) {
        return OzError::InvalidArgument;
    }

    std::uint64_t stack_bytes = cfg.stack_size;
    if (stack_bytes == 0 && has_manifest) {
        stack_bytes = ws.manifest.stack_size;
    }
    if (stack_bytes < MIN_STACK_SIZE) {
        stack_bytes = MIN_STACK_SIZE;
    }
    stack_bytes = align_up_page(stack_bytes);
    if (stack_bytes == 0) {
        return OzError::InvalidArgument;
    }
    const std::size_t stack_pages = static_cast<std::size_t>(stack_bytes / PAGE_SIZE);

    std::uint64_t heap_bytes = cfg.premapped_heap_size;
    if (heap_bytes == 0 && has_manifest && ws.manifest.heap_policy == proc_env::HeapPolicy::Premapped) {
        heap_bytes = ws.manifest.initial_heap_size;
    }
    if (heap_bytes > 0) {
        heap_bytes = align_up_page(heap_bytes);
        if (heap_bytes == 0 || (cfg.premapped_heap_vaddr & (PAGE_SIZE - 1)) != 0) {
            return OzError::InvalidArgument;
        }
    }

    auto cspace_slot = rt::RootCSpace::alloc();
    auto vspace_slot = rt::RootCSpace::alloc();
    auto tcb_slot = rt::RootCSpace::alloc();
    if (!cspace_slot.is_ok() || !vspace_slot.is_ok() || !tcb_slot.is_ok()) {
        return OzError::OutOfSlots;
    }

    SpawnedProcess result{};
    result.cspace = std::move(cspace_slot.value());
    result.vspace = std::move(vspace_slot.value());
    result.tcb = std::move(tcb_slot.value());
    result.entry_point = ehdr->e_entry;
    result.root_cnode_size_bits = child_bits;

    if (auto r = kproto::ram::retype(cfg.ram, CapType::CNode, child_bits, result.cspace.cptr()); !r.is_ok()) {
        return r.error();
    }
    if (cfg.existing_vspace.is_valid()) {
        if (auto r = kproto::cnode::copy(sys::CPTR_ROOT, result.vspace.cptr(), cfg.existing_vspace, CapRights::ALL);
            !r.is_ok()) {
            return r.error();
        }
    } else {
        if (auto r = kproto::ram::retype(cfg.ram, CapType::VSpace, 4, result.vspace.cptr()); !r.is_ok()) {
            return r.error();
        }
    }
    if (auto r = kproto::ram::retype(cfg.ram, CapType::TCB, 0, result.tcb.cptr()); !r.is_ok()) {
        return r.error();
    }

    StagingMapper staging(cfg.self_vspace, cfg.ram, cfg.staging_vaddr);
    if (auto r = staging.init(); !r.is_ok()) {
        return r.error();
    }

    ChildVSpaceMapper child_vm(result.vspace.cptr(), cfg.ram, ws.child_pts);

    // 1. Load PT_LOAD segments.
    for (std::uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        const auto* ph = reinterpret_cast<const elf::Elf64_Phdr*>(
            elf_data + ehdr->e_phoff + (static_cast<std::uint64_t>(i) * ehdr->e_phentsize));
        if (ph->p_type != elf::PT_LOAD || ph->p_memsz == 0) {
            continue;
        }

        const std::uint64_t vaddr = ph->p_vaddr;
        const std::uint64_t vaddr_aligned = vaddr & ~(PAGE_SIZE - 1);
        const std::uint64_t vaddr_off = vaddr - vaddr_aligned;
        const std::uint64_t map_size = align_up_page(ph->p_memsz + vaddr_off);
        if (map_size == 0) {
            return OzError::InvalidArgument;
        }
        const std::uint64_t num_pages = map_size / PAGE_SIZE;

        std::uint64_t flags = MapFrameFlags::NONE;
        if ((ph->p_flags & elf::PF_W) != 0) {
            flags |= MapFrameFlags::WRITABLE;
        }
        if ((ph->p_flags & elf::PF_X) != 0) {
            flags |= MapFrameFlags::EXECUTABLE;
        }

        for (std::uint64_t p = 0; p < num_pages; ++p) {
            auto frame_res = rt::RootCSpace::alloc();
            if (!frame_res.is_ok()) {
                return frame_res.error();
            }
            rt::OwnedCPtr frame = std::move(frame_res.value());
            if (auto r = kproto::ram::retype(cfg.ram, CapType::Frame, 1, frame.cptr()); !r.is_ok()) {
                return r.error();
            }
            if (auto r = staging.map_page(frame.cptr(), 0); !r.is_ok()) {
                return r.error();
            }

            std::memset(staging.ptr(), 0, PAGE_SIZE);
            const std::uint64_t cur_va = vaddr_aligned + (p * PAGE_SIZE);
            if (cur_va + PAGE_SIZE > vaddr && cur_va < vaddr + ph->p_filesz) {
                const std::uint64_t copy_start = (cur_va < vaddr) ? vaddr : cur_va;
                const std::uint64_t seg_end = vaddr + ph->p_filesz;
                const std::uint64_t copy_end = (cur_va + PAGE_SIZE > seg_end) ? seg_end : (cur_va + PAGE_SIZE);
                const std::size_t copy_size = static_cast<std::size_t>(copy_end - copy_start);
                const std::uint64_t file_off = ph->p_offset + (copy_start - vaddr);
                const std::uint64_t dst_off = copy_start - cur_va;
                std::memcpy(staging.ptr() + dst_off, elf_data + file_off, copy_size);
            }

            staging.unmap_page();
            if (auto r = child_vm.map_page(cur_va, frame.cptr(), 0, flags); !r.is_ok()) {
                return r.error();
            }
        }
    }

    // 2. Optionally allocate and map premapped heap.
    if (heap_bytes > 0) {
        const std::size_t heap_pages = static_cast<std::size_t>(heap_bytes / PAGE_SIZE);
        auto heap_frame_res = rt::RootCSpace::alloc();
        if (!heap_frame_res.is_ok()) {
            return heap_frame_res.error();
        }
        rt::OwnedCPtr heap_frame = std::move(heap_frame_res.value());
        if (auto r = kproto::ram::retype(cfg.ram, CapType::Frame, heap_pages, heap_frame.cptr()); !r.is_ok()) {
            return r.error();
        }
        for (std::size_t p = 0; p < heap_pages; ++p) {
            const std::uint64_t va = cfg.premapped_heap_vaddr + (static_cast<std::uint64_t>(p) * PAGE_SIZE);
            if (auto r = child_vm.map_page(va, heap_frame.cptr(), static_cast<std::uint64_t>(p), MapFrameFlags::WRITABLE);
                !r.is_ok()) {
                return r.error();
            }
        }
        result.heap_base = cfg.premapped_heap_vaddr;
        result.heap_size = heap_bytes;
    }

    // 3. Build refreshed StartupInfo.
    proc_env::StartupInfo& startup_info = ws.startup_info;
    startup_info.root_cnode_size_bits = child_bits;
    startup_info.heap_base = result.heap_base;
    startup_info.heap_size = result.heap_size;

    for (std::size_t i = 0; i < cfg.argc; ++i) {
        if (!startup_info.add_arg(cfg.argv[i])) {
            return OzError::InvalidArgument;
        }
    }

    // 4. Populate child root CNode with compact slot indices.
    const std::uint32_t slot_limit = static_cast<std::uint32_t>(std::uint32_t{1} << child_bits);
    if (cfg.grant_self_vspace) {
        const sys::CPtr dest{oz::compose_cptr(
            result.cspace.cptr().raw, CAP_SELF_VSPACE, child_bits, rt::RootCSpace::root_size_bits())};
        if (dest.is_null()) {
            return OzError::InvalidCptr;
        }
        if (auto r = kproto::cnode::copy(sys::CPTR_ROOT, dest, result.vspace.cptr(), CapRights::ALL); !r.is_ok()) {
            return r.error();
        }
        if (!startup_info.add_cap(proc_env::names::SELF_VSPACE, CAP_SELF_VSPACE)) {
            return OzError::OutOfSlots;
        }
    }

    std::uint32_t next_slot = 1;
    if (cfg.grant_self_cnode) {
        if (auto r = insert_child_cap(result.cspace.cptr(), child_bits, next_slot, slot_limit,
                                      startup_info, proc_env::names::SELF_CNODE,
                                      result.cspace.cptr(), CapRights::ALL);
            !r.is_ok()) {
            return r.error();
        }
    }
    if (cfg.grant_self_tcb) {
        if (auto r = insert_child_cap(result.cspace.cptr(), child_bits, next_slot, slot_limit,
                                      startup_info, proc_env::names::SELF_TCB,
                                      result.tcb.cptr(), CapRights::ALL);
            !r.is_ok()) {
            return r.error();
        }
    }
    if (cfg.exit_notif.is_valid()) {
        const CapRights exit_rights = CapRights::for_send_notification(SlotRights::NONE, CommRights::NONE);
        if (auto r = insert_child_cap(result.cspace.cptr(), child_bits, next_slot, slot_limit,
                                      startup_info, proc_env::names::EXIT_NOTIF,
                                      cfg.exit_notif, exit_rights);
            !r.is_ok()) {
            return r.error();
        }
    }
    for (std::size_t i = 0; i < cfg.cap_count; ++i) {
        const InitialCap& cap = cfg.caps[i];
        if (!cap.name || cap.src.is_null()) {
            return OzError::InvalidArgument;
        }
        if (auto r = insert_child_cap(result.cspace.cptr(), child_bits, next_slot, slot_limit,
                                      startup_info, cap.name, cap.src, cap.rights, cap.flags);
            !r.is_ok()) {
            return r.error();
        }
    }

    // 5. Allocate and map child stack, placing StartupInfo at the top of the last page.
    const std::uint64_t stack_base_vaddr = STACK_TOP_VADDR - stack_bytes;
    result.stack_top = STACK_TOP_VADDR - 8;

    for (std::size_t p = 0; p < stack_pages; ++p) {
        auto frame_res = rt::RootCSpace::alloc();
        if (!frame_res.is_ok()) {
            return frame_res.error();
        }
        rt::OwnedCPtr stack_frame = std::move(frame_res.value());
        if (auto r = kproto::ram::retype(cfg.ram, CapType::Frame, 1, stack_frame.cptr()); !r.is_ok()) {
            return r.error();
        }
        if (auto r = staging.map_page(stack_frame.cptr(), 0); !r.is_ok()) {
            return r.error();
        }
        std::memset(staging.ptr(), 0, PAGE_SIZE);

        if (p + 1 == stack_pages) {
            constexpr std::size_t INFO_SIZE = sizeof(proc_env::StartupInfo);
            const std::uint64_t info_offset = (PAGE_SIZE - INFO_SIZE - 16) & ~std::uint64_t{15};
            std::memcpy(staging.ptr() + info_offset, &startup_info, INFO_SIZE);
            const std::uint64_t page_va = stack_base_vaddr + (static_cast<std::uint64_t>(p) * PAGE_SIZE);
            const std::uint64_t child_info_vaddr = page_va + info_offset;
            const std::uint64_t ptr_offset = info_offset - 8;
            std::memcpy(staging.ptr() + ptr_offset, &child_info_vaddr, sizeof(child_info_vaddr));
            result.stack_top = page_va + ptr_offset;
        }

        staging.unmap_page();
        const std::uint64_t stack_va = stack_base_vaddr + (static_cast<std::uint64_t>(p) * PAGE_SIZE);
        if (auto r = child_vm.map_page(stack_va, stack_frame.cptr(), 0, MapFrameFlags::WRITABLE); !r.is_ok()) {
            return r.error();
        }
    }

    // 6. Configure TCB (CSpace, VSpace, RIP, RSP).
    if (auto r = kproto::tcb::set_cspace(result.tcb.cptr(), result.cspace.cptr()); !r.is_ok()) {
        return r.error();
    }
    if (auto r = kproto::tcb::set_vspace(result.tcb.cptr(), result.vspace.cptr()); !r.is_ok()) {
        return r.error();
    }
    if (auto r = kproto::tcb::set_context(result.tcb.cptr(), result.entry_point, result.stack_top); !r.is_ok()) {
        return r.error();
    }

    return result;
}

} // namespace oz::loader
