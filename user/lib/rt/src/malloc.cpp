#include <oz/rt/heap.hpp>
#include <oz/rt/sync.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace {

constexpr std::size_t PAGE_SIZE = 4096;
constexpr std::size_t MIN_CHUNK_PAGES = 16; // 64 KiB
constexpr std::size_t MIN_ALIGN = 16;
constexpr std::size_t MAX_SIZE = ~std::size_t{0};
constexpr std::uint64_t BLOCK_MAGIC = 0x4F5A4D414C4C4F43ULL; // "OZMALLOC"

struct alignas(16) BlockHeader {
    std::size_t size;          // Payload size (16-byte aligned)
    BlockHeader* next;         // Next block in address-ordered list
    BlockHeader* prev;         // Previous block in address-ordered list
    std::uint64_t magic;       // Integrity verification magic
    bool is_free;              // Whether this block is free
    std::uint8_t padding[15];  // Explicit padding for 16-byte alignment (zero implicit holes)
};
static_assert(sizeof(BlockHeader) == 48 && sizeof(BlockHeader) % 16 == 0,
              "BlockHeader size must be 48 bytes (16-byte aligned)");

constinit oz::rt::Spinlock g_heap_lock{};
BlockHeader* block_list_head = nullptr;
BlockHeader* block_list_tail = nullptr;

inline bool align_up_size(std::size_t value, std::size_t alignment, std::size_t& out) noexcept {
    const std::size_t mask = alignment - 1;
    if (value > MAX_SIZE - mask) {
        return false;
    }
    out = (value + mask) & ~mask;
    return true;
}

inline bool are_physically_adjacent(const BlockHeader* a, const BlockHeader* b) noexcept {
    if (!a || !b) {
        return false;
    }
    const auto a_end = reinterpret_cast<std::uintptr_t>(a) + sizeof(BlockHeader) + a->size;
    return a_end == reinterpret_cast<std::uintptr_t>(b);
}

inline BlockHeader* coalesce_with_next(BlockHeader* bh) noexcept {
    if (!bh || !bh->next) {
        return bh;
    }
    BlockHeader* next_block = bh->next;
    if (next_block->magic == BLOCK_MAGIC && next_block->is_free &&
        are_physically_adjacent(bh, next_block)) {
        bh->size += sizeof(BlockHeader) + next_block->size;
        bh->next = next_block->next;
        if (next_block->next) {
            next_block->next->prev = bh;
        } else {
            block_list_tail = bh;
        }
        next_block->magic = 0;
    }
    return bh;
}

BlockHeader* split_block(BlockHeader* block, std::size_t size) noexcept {
    if (block->size < size + sizeof(BlockHeader) + MIN_ALIGN) {
        return nullptr;
    }
    const std::size_t remaining_size = block->size - size - sizeof(BlockHeader);
    auto* next_block = reinterpret_cast<BlockHeader*>(
        reinterpret_cast<std::uint8_t*>(block) + sizeof(BlockHeader) + size);
    next_block->size = remaining_size;
    next_block->next = block->next;
    next_block->prev = block;
    next_block->magic = BLOCK_MAGIC;
    next_block->is_free = true;
    if (block->next) {
        block->next->prev = next_block;
    } else {
        block_list_tail = next_block;
    }
    block->next = next_block;
    block->size = size;
    return next_block;
}

// Inserts a freshly acquired chunk in ascending virtual address order and
// coalesces with physically adjacent free neighbors.
BlockHeader* insert_and_coalesce(void* raw_chunk, std::size_t alloc_bytes) noexcept {
    auto* new_chunk = reinterpret_cast<BlockHeader*>(raw_chunk);
    const auto new_addr = reinterpret_cast<std::uintptr_t>(new_chunk);

    new_chunk->size = alloc_bytes - sizeof(BlockHeader);
    new_chunk->magic = BLOCK_MAGIC;
    new_chunk->is_free = true;

    BlockHeader* prev_node = block_list_tail;
    while (prev_node && reinterpret_cast<std::uintptr_t>(prev_node) > new_addr) {
        prev_node = prev_node->prev;
    }

    if (!prev_node) {
        new_chunk->prev = nullptr;
        new_chunk->next = block_list_head;
        if (block_list_head) {
            block_list_head->prev = new_chunk;
        } else {
            block_list_tail = new_chunk;
        }
        block_list_head = new_chunk;
    } else {
        new_chunk->prev = prev_node;
        new_chunk->next = prev_node->next;
        if (prev_node->next) {
            prev_node->next->prev = new_chunk;
        } else {
            block_list_tail = new_chunk;
        }
        prev_node->next = new_chunk;
    }

    // Coalesce with next first (keeps new_chunk pointer valid).
    new_chunk = coalesce_with_next(new_chunk);

    // Coalesce with prev if adjacent and free.
    if (new_chunk->prev && new_chunk->prev->magic == BLOCK_MAGIC && new_chunk->prev->is_free &&
        are_physically_adjacent(new_chunk->prev, new_chunk)) {
        new_chunk = coalesce_with_next(new_chunk->prev);
    }

    return new_chunk;
}

inline bool find_aligned_offset(BlockHeader* b,
                                std::size_t alignment,
                                std::size_t size,
                                std::uintptr_t& out_new_hdr,
                                std::uintptr_t& out_payload) noexcept {
    const auto b_addr = reinterpret_cast<std::uintptr_t>(b);
    const auto p_addr = b_addr + sizeof(BlockHeader);
    if ((p_addr % alignment) == 0) {
        if (b->size >= size) {
            out_new_hdr = b_addr;
            out_payload = p_addr;
            return true;
        }
        return false;
    }

    const std::uintptr_t mask = alignment - 1;
    if (p_addr > (~std::uintptr_t{0}) - mask) {
        return false;
    }
    std::uintptr_t cand_p = (p_addr + mask) & ~mask;
    std::uintptr_t cand_hdr = cand_p - sizeof(BlockHeader);
    while (cand_hdr - b_addr < sizeof(BlockHeader) + MIN_ALIGN) {
        if (cand_p > (~std::uintptr_t{0}) - alignment) {
            return false;
        }
        cand_p += alignment;
        cand_hdr = cand_p - sizeof(BlockHeader);
    }

    const std::uintptr_t needed_from_b = (cand_p - p_addr) + size;
    if (needed_from_b < size) {
        return false;
    }
    if (b->size >= needed_from_b) {
        out_new_hdr = cand_hdr;
        out_payload = cand_p;
        return true;
    }
    return false;
}

inline void* allocate_aligned_from_block(BlockHeader* curr,
                                         std::uintptr_t new_hdr_addr,
                                         std::uintptr_t payload_addr,
                                         std::size_t size) noexcept {
    if (new_hdr_addr != reinterpret_cast<std::uintptr_t>(curr)) {
        const std::size_t front_payload_size =
            new_hdr_addr - reinterpret_cast<std::uintptr_t>(curr) - sizeof(BlockHeader);
        BlockHeader* aligned_block = split_block(curr, front_payload_size);
        if (!aligned_block) {
            return nullptr;
        }
        curr = aligned_block;
    }

    split_block(curr, size);
    curr->is_free = false;
    return reinterpret_cast<void*>(payload_addr);
}

inline bool compute_chunk_pages(std::size_t total_needed,
                                std::size_t& out_pages,
                                std::size_t& out_alloc_bytes) noexcept {
    if (total_needed > MAX_SIZE - (PAGE_SIZE - 1)) {
        return false;
    }
    std::size_t pages = (total_needed + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages < MIN_CHUNK_PAGES) {
        pages = MIN_CHUNK_PAGES;
    }
    if (pages > MAX_SIZE / PAGE_SIZE) {
        return false;
    }
    out_pages = pages;
    out_alloc_bytes = pages * PAGE_SIZE;
    return true;
}

inline void* find_first_fit_locked(std::size_t aligned_size) noexcept {
    BlockHeader* curr = block_list_head;
    while (curr) {
        if (curr->magic == BLOCK_MAGIC && curr->is_free && curr->size >= aligned_size) {
            split_block(curr, aligned_size);
            curr->is_free = false;
            return reinterpret_cast<void*>(reinterpret_cast<std::uint8_t*>(curr) + sizeof(BlockHeader));
        }
        curr = curr->next;
    }
    return nullptr;
}

inline void* find_aligned_fit_locked(std::size_t alignment, std::size_t aligned_size) noexcept {
    BlockHeader* curr = block_list_head;
    while (curr) {
        if (curr->magic == BLOCK_MAGIC && curr->is_free) {
            std::uintptr_t new_hdr_addr = 0;
            std::uintptr_t payload_addr = 0;
            if (find_aligned_offset(curr, alignment, aligned_size, new_hdr_addr, payload_addr)) {
                return allocate_aligned_from_block(curr, new_hdr_addr, payload_addr, aligned_size);
            }
        }
        curr = curr->next;
    }
    return nullptr;
}

} // namespace

extern "C" {

void* malloc(std::size_t size) noexcept {
    if (size == 0) {
        return nullptr;
    }

    std::size_t aligned_size = 0;
    if (!align_up_size(size, MIN_ALIGN, aligned_size)) {
        return nullptr;
    }

    // Fast path: search existing free blocks under lock.
    {
        oz::rt::ScopedLock<oz::rt::Spinlock> guard(g_heap_lock);
        if (void* ptr = find_first_fit_locked(aligned_size)) {
            return ptr;
        }
    }

    // Slow path: acquire new backing pages outside the heap lock.
    if (aligned_size > MAX_SIZE - sizeof(BlockHeader)) {
        return nullptr;
    }
    std::size_t pages = 0;
    std::size_t alloc_bytes = 0;
    if (!compute_chunk_pages(aligned_size + sizeof(BlockHeader), pages, alloc_bytes)) {
        return nullptr;
    }

    auto acquire_res = oz::rt::heap_acquire_pages(pages);
    if (!acquire_res.is_ok()) {
        return nullptr;
    }

    void* result = nullptr;
    {
        oz::rt::ScopedLock<oz::rt::Spinlock> guard(g_heap_lock);
        BlockHeader* new_chunk = insert_and_coalesce(acquire_res.value(), alloc_bytes);
        if (new_chunk->is_free && new_chunk->size >= aligned_size) {
            split_block(new_chunk, aligned_size);
            new_chunk->is_free = false;
            result = reinterpret_cast<void*>(reinterpret_cast<std::uint8_t*>(new_chunk) + sizeof(BlockHeader));
        } else {
            result = find_first_fit_locked(aligned_size);
        }
    }
    return result;
}

void free(void* ptr) noexcept {
    if (!ptr) {
        return;
    }

    oz::rt::ScopedLock<oz::rt::Spinlock> guard(g_heap_lock);
    auto* bh = reinterpret_cast<BlockHeader*>(static_cast<std::uint8_t*>(ptr) - sizeof(BlockHeader));
    if (bh->magic != BLOCK_MAGIC || bh->is_free) {
        return; // Corrupted, invalid, or double-freed pointer
    }

    bh->is_free = true;
    bh = coalesce_with_next(bh);

    if (bh->prev && bh->prev->magic == BLOCK_MAGIC && bh->prev->is_free &&
        are_physically_adjacent(bh->prev, bh)) {
        (void)coalesce_with_next(bh->prev);
    }
}

void* calloc(std::size_t count, std::size_t size) noexcept {
    if (count == 0 || size == 0) {
        return nullptr;
    }
    if (count > MAX_SIZE / size) {
        return nullptr;
    }
    const std::size_t total = count * size;
    void* ptr = malloc(total);
    if (!ptr) {
        return nullptr;
    }
    std::memset(ptr, 0, total);
    return ptr;
}

void* realloc(void* ptr, std::size_t size) noexcept {
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        free(ptr);
        return nullptr;
    }

    std::size_t aligned_size = 0;
    if (!align_up_size(size, MIN_ALIGN, aligned_size)) {
        return nullptr;
    }

    std::size_t old_size = 0;
    {
        oz::rt::ScopedLock<oz::rt::Spinlock> guard(g_heap_lock);
        auto* bh = reinterpret_cast<BlockHeader*>(static_cast<std::uint8_t*>(ptr) - sizeof(BlockHeader));
        if (bh->magic != BLOCK_MAGIC || bh->is_free) {
            return nullptr;
        }

        // Shrink or same size in-place.
        if (bh->size >= aligned_size) {
            if (BlockHeader* rem = split_block(bh, aligned_size)) {
                (void)coalesce_with_next(rem);
            }
            return ptr;
        }

        // Grow in-place into adjacent free next block if sufficient.
        if (bh->next && bh->next->magic == BLOCK_MAGIC && bh->next->is_free &&
            are_physically_adjacent(bh, bh->next) &&
            bh->size + sizeof(BlockHeader) + bh->next->size >= aligned_size) {
            (void)coalesce_with_next(bh);
            if (BlockHeader* rem = split_block(bh, aligned_size)) {
                (void)coalesce_with_next(rem);
            }
            return ptr;
        }

        old_size = bh->size;
    }

    // Relocate outside lock.
    void* next_ptr = malloc(size);
    if (!next_ptr) {
        return nullptr; // Preserve original allocation on failure.
    }
    const std::size_t copy_bytes = (old_size < size) ? old_size : size;
    std::memcpy(next_ptr, ptr, copy_bytes);
    free(ptr);
    return next_ptr;
}

void* aligned_alloc(std::size_t alignment, std::size_t size) noexcept {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return nullptr;
    }
    if (alignment <= MIN_ALIGN) {
        return malloc(size);
    }
    if (size == 0) {
        return nullptr;
    }

    std::size_t aligned_size = 0;
    if (!align_up_size(size, MIN_ALIGN, aligned_size)) {
        return nullptr;
    }

    // Fast path: search existing free blocks under lock.
    {
        oz::rt::ScopedLock<oz::rt::Spinlock> guard(g_heap_lock);
        if (void* ptr = find_aligned_fit_locked(alignment, aligned_size)) {
            return ptr;
        }
    }

    // Slow path: ensure fresh chunk has enough headroom for header + front split + alignment.
    constexpr std::size_t OVERHEAD = 2 * sizeof(BlockHeader) + MIN_ALIGN;
    if (aligned_size > MAX_SIZE - OVERHEAD || alignment > MAX_SIZE - OVERHEAD - aligned_size) {
        return nullptr;
    }
    std::size_t pages = 0;
    std::size_t alloc_bytes = 0;
    if (!compute_chunk_pages(aligned_size + alignment + OVERHEAD, pages, alloc_bytes)) {
        return nullptr;
    }

    auto acquire_res = oz::rt::heap_acquire_pages(pages);
    if (!acquire_res.is_ok()) {
        return nullptr;
    }

    void* result = nullptr;
    {
        oz::rt::ScopedLock<oz::rt::Spinlock> guard(g_heap_lock);
        BlockHeader* new_chunk = insert_and_coalesce(acquire_res.value(), alloc_bytes);
        std::uintptr_t new_hdr_addr = 0;
        std::uintptr_t payload_addr = 0;
        if (new_chunk->is_free &&
            find_aligned_offset(new_chunk, alignment, aligned_size, new_hdr_addr, payload_addr)) {
            result = allocate_aligned_from_block(new_chunk, new_hdr_addr, payload_addr, aligned_size);
        } else {
            result = find_aligned_fit_locked(alignment, aligned_size);
        }
    }
    return result;
}

} // extern "C"

void* operator new(std::size_t size) {
    return malloc(size);
}

void* operator new[](std::size_t size) {
    return malloc(size);
}

void* operator new(std::size_t size, std::align_val_t alignment) {
    return aligned_alloc(static_cast<std::size_t>(alignment), size);
}

void* operator new[](std::size_t size, std::align_val_t alignment) {
    return aligned_alloc(static_cast<std::size_t>(alignment), size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return malloc(size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return malloc(size);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return aligned_alloc(static_cast<std::size_t>(alignment), size);
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return aligned_alloc(static_cast<std::size_t>(alignment), size);
}

void operator delete(void* ptr) noexcept {
    free(ptr);
}

void operator delete[](void* ptr) noexcept {
    free(ptr);
}

void operator delete(void* ptr, std::size_t size) noexcept {
    (void)size;
    free(ptr);
}

void operator delete[](void* ptr, std::size_t size) noexcept {
    (void)size;
    free(ptr);
}

void operator delete(void* ptr, std::align_val_t alignment) noexcept {
    (void)alignment;
    free(ptr);
}

void operator delete[](void* ptr, std::align_val_t alignment) noexcept {
    (void)alignment;
    free(ptr);
}

void operator delete(void* ptr, std::size_t size, std::align_val_t alignment) noexcept {
    (void)size;
    (void)alignment;
    free(ptr);
}

void operator delete[](void* ptr, std::size_t size, std::align_val_t alignment) noexcept {
    (void)size;
    (void)alignment;
    free(ptr);
}

void operator delete(void* ptr, const std::nothrow_t&) noexcept {
    free(ptr);
}

void operator delete[](void* ptr, const std::nothrow_t&) noexcept {
    free(ptr);
}

void operator delete(void* ptr, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    (void)alignment;
    free(ptr);
}

void operator delete[](void* ptr, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    (void)alignment;
    free(ptr);
}
