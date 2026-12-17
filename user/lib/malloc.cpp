#include "syscall.hpp"
#include "heap_provider.hpp"
#include "../src/common/ipc/StartupInfo.hpp"
#include <new>

namespace oz {

PremappedProvider g_premapped_provider;
UntypedProvider   g_untyped_provider;
ManagedProvider   g_managed_provider;
IHeapBackingProvider* g_active_heap_provider{&g_untyped_provider};

void init_default_heap_provider(const ProcessStartupInfo* info) {
    if (info && info->has_premapped_heap()) {
        g_premapped_provider.init(info->heap_base, info->heap_size);
        set_heap_provider(&g_premapped_provider);
        return;
    }

    if (info && info->has_cap(CapRole::UNTYPED)) {
        g_untyped_provider.init(encode_cptr(CAP_RAM, 12));
        set_heap_provider(&g_untyped_provider);
        return;
    }

    // info が nullptr の場合やレガシー起動プロセスの場合は RamProvider (CAP_RAM = 240) を使用
    g_untyped_provider.init(encode_cptr(CAP_RAM, 12));
    set_heap_provider(&g_untyped_provider);
}

} // namespace oz

namespace {
    struct alignas(16) BlockHeader {
        std::size_t size;          // Payload size (16-byte aligned)
        bool is_free;              // Whether this block is free
        std::uint8_t padding[7];   // Padding to maintain 16-byte alignment
        BlockHeader* next;         // Next block in memory list
        BlockHeader* prev;         // Previous block in memory list
        std::uint64_t magic;       // Integrity verification magic
    };
    static_assert(sizeof(BlockHeader) == 48 && sizeof(BlockHeader) % 16 == 0, "BlockHeader size must be 48 bytes (16-byte aligned)");

    constexpr std::uint64_t BLOCK_MAGIC = 0x4F5A4D414C4C4F43ULL; // "OZMALLOC"

    BlockHeader* block_list_head = nullptr;
    BlockHeader* block_list_tail = nullptr;
    
    [[maybe_unused]] static constexpr std::uint32_t CAP_SELF_VSPACE = 0;
    [[maybe_unused]] static constexpr std::uint32_t CAP_RAM_SLOT = 240;

    // Helper to check if block B immediately follows block A in virtual address space
    inline bool are_physically_adjacent(const BlockHeader* a, const BlockHeader* b) {
        if (!a || !b) return false;
        const auto* a_end = reinterpret_cast<const std::uint8_t*>(a) + sizeof(BlockHeader) + a->size;
        return a_end == reinterpret_cast<const std::uint8_t*>(b);
    }
}

void* malloc(std::size_t size) {
    if (size == 0) return nullptr;
    
    // align to 16 bytes
    size = (size + 15) & ~15ULL;

    // 1. First-fit search in existing blocks
    BlockHeader* curr = block_list_head;
    while (curr) {
        if (curr->magic == BLOCK_MAGIC && curr->is_free && curr->size >= size) {
            // Split block if remaining space can hold a new BlockHeader + at least 16 bytes payload
            if (curr->size >= size + sizeof(BlockHeader) + 16) {
                std::size_t remaining_size = curr->size - size - sizeof(BlockHeader);
                auto* new_block = reinterpret_cast<BlockHeader*>(
                    reinterpret_cast<std::uint8_t*>(curr) + sizeof(BlockHeader) + size
                );
                new_block->size = remaining_size;
                new_block->is_free = true;
                new_block->magic = BLOCK_MAGIC;
                new_block->next = curr->next;
                new_block->prev = curr;
                if (curr->next) {
                    curr->next->prev = new_block;
                } else {
                    block_list_tail = new_block;
                }
                curr->next = new_block;
                curr->size = size;
            }
            curr->is_free = false;
            return reinterpret_cast<void*>(reinterpret_cast<std::uint8_t*>(curr) + sizeof(BlockHeader));
        }
        curr = curr->next;
    }

    // 2. Allocate new memory chunk from active heap provider
    std::size_t total_needed = size + sizeof(BlockHeader);
    std::uint64_t pages = (total_needed + 4095) / 4096;
    if (pages < 16) pages = 16; // alloc chunks of 16 pages (64KB)
    std::uint64_t alloc_bytes = pages * 4096;

    auto acquire_res = oz::get_heap_provider()->acquire_pages(pages);
    if (!acquire_res.is_ok()) return nullptr;

    auto* new_chunk = reinterpret_cast<BlockHeader*>(acquire_res.value());

    new_chunk->size = alloc_bytes - sizeof(BlockHeader);
    new_chunk->is_free = true;
    new_chunk->magic = BLOCK_MAGIC;
    new_chunk->next = nullptr;
    new_chunk->prev = block_list_tail;

    if (block_list_tail) {
        block_list_tail->next = new_chunk;
    } else {
        block_list_head = new_chunk;
    }
    block_list_tail = new_chunk;

    // Check if new chunk can be coalesced with previous adjacent free block
    if (new_chunk->prev && new_chunk->prev->magic == BLOCK_MAGIC && new_chunk->prev->is_free &&
        are_physically_adjacent(new_chunk->prev, new_chunk)) {
        BlockHeader* prev_block = new_chunk->prev;
        prev_block->size += sizeof(BlockHeader) + new_chunk->size;
        prev_block->next = nullptr;
        block_list_tail = prev_block;
        new_chunk->magic = 0;
        new_chunk = prev_block;
    }

    // Split block if remaining space is sufficient
    if (new_chunk->size >= size + sizeof(BlockHeader) + 16) {
        std::size_t remaining_size = new_chunk->size - size - sizeof(BlockHeader);
        auto* split_block = reinterpret_cast<BlockHeader*>(
            reinterpret_cast<std::uint8_t*>(new_chunk) + sizeof(BlockHeader) + size
        );
        split_block->size = remaining_size;
        split_block->is_free = true;
        split_block->magic = BLOCK_MAGIC;
        split_block->next = nullptr;
        split_block->prev = new_chunk;
        new_chunk->next = split_block;
        block_list_tail = split_block;
        new_chunk->size = size;
    }

    new_chunk->is_free = false;
    return reinterpret_cast<void*>(reinterpret_cast<std::uint8_t*>(new_chunk) + sizeof(BlockHeader));
}

void free(void* ptr) {
    if (!ptr) return;

    auto* bh = reinterpret_cast<BlockHeader*>(static_cast<std::uint8_t*>(ptr) - sizeof(BlockHeader));
    if (bh->magic != BLOCK_MAGIC) {
        return; // Corrupted or invalid pointer
    }

    bh->is_free = true;

    // Coalesce with next block if free and physically adjacent
    if (bh->next && bh->next->magic == BLOCK_MAGIC && bh->next->is_free && are_physically_adjacent(bh, bh->next)) {
        BlockHeader* next_block = bh->next;
        bh->size += sizeof(BlockHeader) + next_block->size;
        bh->next = next_block->next;
        if (next_block->next) {
            next_block->next->prev = bh;
        } else {
            block_list_tail = bh;
        }
        next_block->magic = 0; // Invalidate old header
    }

    // Coalesce with prev block if free and physically adjacent
    if (bh->prev && bh->prev->magic == BLOCK_MAGIC && bh->prev->is_free && are_physically_adjacent(bh->prev, bh)) {
        BlockHeader* prev_block = bh->prev;
        prev_block->size += sizeof(BlockHeader) + bh->size;
        prev_block->next = bh->next;
        if (bh->next) {
            bh->next->prev = prev_block;
        } else {
            block_list_tail = prev_block;
        }
        bh->magic = 0; // Invalidate old header
    }
}

void* aligned_alloc(std::size_t alignment, std::size_t size) {
    if (alignment <= 16) {
        return malloc(size);
    }
    if (size == 0) return nullptr;
    if ((alignment & (alignment - 1)) != 0) return nullptr;

    size = (size + 15) & ~15ULL;

    auto find_aligned_offset = [alignment, size](BlockHeader* b, std::uintptr_t& out_new_hdr, std::uintptr_t& out_payload) -> bool {
        std::uintptr_t b_addr = reinterpret_cast<std::uintptr_t>(b);
        std::uintptr_t p_addr = b_addr + sizeof(BlockHeader);
        if ((p_addr % alignment) == 0) {
            if (b->size >= size) {
                out_new_hdr = b_addr;
                out_payload = p_addr;
                return true;
            }
            return false;
        }

        std::uintptr_t cand_p = (p_addr + alignment - 1) & ~(alignment - 1);
        std::uintptr_t cand_hdr = cand_p - sizeof(BlockHeader);
        if (cand_hdr - b_addr < sizeof(BlockHeader) + 16) {
            cand_p += alignment;
            cand_hdr = cand_p - sizeof(BlockHeader);
        }

        std::uintptr_t needed_from_b = (cand_p - p_addr) + size;
        if (b->size >= needed_from_b) {
            out_new_hdr = cand_hdr;
            out_payload = cand_p;
            return true;
        }
        return false;
    };

    BlockHeader* curr = block_list_head;
    while (curr) {
        if (curr->magic == BLOCK_MAGIC && curr->is_free) {
            std::uintptr_t new_hdr_addr = 0;
            std::uintptr_t payload_addr = 0;
            if (find_aligned_offset(curr, new_hdr_addr, payload_addr)) {
                if (new_hdr_addr != reinterpret_cast<std::uintptr_t>(curr)) {
                    std::size_t front_payload_size = new_hdr_addr - reinterpret_cast<std::uintptr_t>(curr) - sizeof(BlockHeader);
                    auto* new_block = reinterpret_cast<BlockHeader*>(new_hdr_addr);
                    new_block->size = curr->size - (new_hdr_addr - reinterpret_cast<std::uintptr_t>(curr));
                    new_block->is_free = true;
                    new_block->magic = BLOCK_MAGIC;
                    new_block->next = curr->next;
                    new_block->prev = curr;
                    if (curr->next) {
                        curr->next->prev = new_block;
                    } else {
                        block_list_tail = new_block;
                    }
                    curr->next = new_block;
                    curr->size = front_payload_size;
                    curr = new_block;
                }

                if (curr->size >= size + sizeof(BlockHeader) + 16) {
                    std::size_t remaining_size = curr->size - size - sizeof(BlockHeader);
                    auto* split_block = reinterpret_cast<BlockHeader*>(
                        reinterpret_cast<std::uint8_t*>(curr) + sizeof(BlockHeader) + size
                    );
                    split_block->size = remaining_size;
                    split_block->is_free = true;
                    split_block->magic = BLOCK_MAGIC;
                    split_block->next = curr->next;
                    split_block->prev = curr;
                    if (curr->next) {
                        curr->next->prev = split_block;
                    } else {
                        block_list_tail = split_block;
                    }
                    curr->next = split_block;
                    curr->size = size;
                }
                curr->is_free = false;
                return reinterpret_cast<void*>(payload_addr);
            }
        }
        curr = curr->next;
    }

    std::size_t total_needed = size + sizeof(BlockHeader) + alignment + sizeof(BlockHeader);
    std::uint64_t pages = (total_needed + 4095) / 4096;
    if (pages < 16) pages = 16;
    std::uint64_t alloc_bytes = pages * 4096;

    auto acquire_res = oz::get_heap_provider()->acquire_pages(pages);
    if (!acquire_res.is_ok()) return nullptr;

    auto* new_chunk = reinterpret_cast<BlockHeader*>(acquire_res.value());

    new_chunk->size = alloc_bytes - sizeof(BlockHeader);
    new_chunk->is_free = true;
    new_chunk->magic = BLOCK_MAGIC;
    new_chunk->next = nullptr;
    new_chunk->prev = block_list_tail;

    if (block_list_tail) {
        block_list_tail->next = new_chunk;
    } else {
        block_list_head = new_chunk;
    }
    block_list_tail = new_chunk;

    if (new_chunk->prev && new_chunk->prev->magic == BLOCK_MAGIC && new_chunk->prev->is_free &&
        are_physically_adjacent(new_chunk->prev, new_chunk)) {
        BlockHeader* prev_block = new_chunk->prev;
        prev_block->size += sizeof(BlockHeader) + new_chunk->size;
        prev_block->next = nullptr;
        block_list_tail = prev_block;
        new_chunk->magic = 0;
        new_chunk = prev_block;
    }

    std::uintptr_t new_hdr_addr = 0;
    std::uintptr_t payload_addr = 0;
    if (!find_aligned_offset(new_chunk, new_hdr_addr, payload_addr)) {
        return nullptr;
    }

    if (new_hdr_addr != reinterpret_cast<std::uintptr_t>(new_chunk)) {
        std::size_t front_payload_size = new_hdr_addr - reinterpret_cast<std::uintptr_t>(new_chunk) - sizeof(BlockHeader);
        auto* new_block = reinterpret_cast<BlockHeader*>(new_hdr_addr);
        new_block->size = new_chunk->size - (new_hdr_addr - reinterpret_cast<std::uintptr_t>(new_chunk));
        new_block->is_free = true;
        new_block->magic = BLOCK_MAGIC;
        new_block->next = new_chunk->next;
        new_block->prev = new_chunk;
        if (new_chunk->next) {
            new_chunk->next->prev = new_block;
        } else {
            block_list_tail = new_block;
        }
        new_chunk->next = new_block;
        new_chunk->size = front_payload_size;
        new_chunk = new_block;
    }

    if (new_chunk->size >= size + sizeof(BlockHeader) + 16) {
        std::size_t remaining_size = new_chunk->size - size - sizeof(BlockHeader);
        auto* split_block = reinterpret_cast<BlockHeader*>(
            reinterpret_cast<std::uint8_t*>(new_chunk) + sizeof(BlockHeader) + size
        );
        split_block->size = remaining_size;
        split_block->is_free = true;
        split_block->magic = BLOCK_MAGIC;
        split_block->next = new_chunk->next;
        split_block->prev = new_chunk;
        if (new_chunk->next) {
            new_chunk->next->prev = split_block;
        } else {
            block_list_tail = split_block;
        }
        new_chunk->next = split_block;
        new_chunk->size = size;
    }

    new_chunk->is_free = false;
    return reinterpret_cast<void*>(payload_addr);
}

void* operator new(std::size_t size) { return malloc(size); }
void* operator new[](std::size_t size) { return malloc(size); }
void* operator new(std::size_t size, std::align_val_t al) { return aligned_alloc(static_cast<std::size_t>(al), size); }
void* operator new[](std::size_t size, std::align_val_t al) { return aligned_alloc(static_cast<std::size_t>(al), size); }
void operator delete(void* ptr) noexcept { free(ptr); }
void operator delete[](void* ptr) noexcept { free(ptr); }
void operator delete(void* ptr, std::size_t size) noexcept { (void)size; free(ptr); }
void operator delete[](void* ptr, std::size_t size) noexcept { (void)size; free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { free(ptr); }
void operator delete(void* ptr, std::size_t size, std::align_val_t) noexcept { (void)size; free(ptr); }
void operator delete[](void* ptr, std::size_t size, std::align_val_t) noexcept { (void)size; free(ptr); }

extern "C" void __cxa_pure_virtual() {
    while (true);
}

extern "C" void* memset(void* dest, int val, std::size_t count) {
    std::uint8_t* d = static_cast<std::uint8_t*>(dest);
    while (count--) *d++ = val;
    return dest;
}

extern "C" void* memcpy(void* dest, const void* src, std::size_t count) {
    char* d = static_cast<char*>(dest);
    const char* s = static_cast<const char*>(src);
    while (count--) *d++ = *s++;
    return dest;
}

extern "C" int memcmp(const void* lhs, const void* rhs, std::size_t count) {
    const unsigned char* p1 = static_cast<const unsigned char*>(lhs);
    const unsigned char* p2 = static_cast<const unsigned char*>(rhs);
    while (count--) {
        if (*p1 != *p2) {
            return (*p1 < *p2) ? -1 : 1;
        }
        ++p1;
        ++p2;
    }
    return 0;
}
