#pragma once
#include "core/Capability.hpp"
#include "core/CNode.hpp"
#include "core/Thread.hpp"
#include "core/TCB.hpp"
#include "core/Kernel.hpp"
#include "memory/Address.hpp"
#include <cstdint>
#include <cstddef>
#include <type_traits>
#include <new>

#ifndef SIZE_MAX
#define SIZE_MAX (~static_cast<std::size_t>(0))
#endif

namespace oz {

// Standard-layout TCB + Thread memory block (no per-thread kernel stack).
// Keeping tcb_storage at offset 0 guarantees block base == TCB*.
struct TcbBlockLayout {
    alignas(TCB)    std::uint8_t tcb_storage[sizeof(TCB)];
    alignas(Thread) std::uint8_t thread_storage[sizeof(Thread)];
};

inline constexpr std::size_t TCB_BLOCK_SIZE    = sizeof(TcbBlockLayout);
inline constexpr std::size_t TCB_BLOCK_ALIGN   = alignof(TcbBlockLayout);
inline constexpr std::size_t TCB_THREAD_OFFSET = __builtin_offsetof(TcbBlockLayout, thread_storage);

static_assert(__is_standard_layout(TcbBlockLayout));
static_assert(__builtin_offsetof(TcbBlockLayout, tcb_storage) == 0);
static_assert((TCB_BLOCK_ALIGN % alignof(TrapFrame)) == 0);
static_assert((TCB_THREAD_OFFSET % alignof(Thread)) == 0);

namespace detail {

inline void* untyped_bump_allocate(std::uintptr_t phys_base, std::size_t size_bytes,
                                   std::size_t& watermark, std::size_t bytes,
                                   std::size_t alignment, std::uintptr_t& out_phys) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) return nullptr;
    if (watermark > size_bytes) return nullptr;
    std::size_t mask = alignment - 1;
    if (watermark > (~static_cast<std::size_t>(0) - mask)) return nullptr;
    std::size_t aligned_watermark = (watermark + mask) & ~mask;
    if (aligned_watermark > size_bytes || bytes > (size_bytes - aligned_watermark)) {
        return nullptr;
    }
    out_phys = phys_base + aligned_watermark;
    watermark = aligned_watermark + bytes;
    return reinterpret_cast<void*>(out_phys + DIRECT_MAP_OFFSET);
}

inline TCB* construct_tcb_in_block(void* block_mem, void (*queue_thread_fn)(Thread*)) {
    if (!block_mem) return nullptr;
    std::uint8_t* base = reinterpret_cast<std::uint8_t*>(block_mem);
    void* tcb_mem = base;
    void* thread_mem = base + TCB_THREAD_OFFSET;

    Thread* thread = new (thread_mem) Thread(
        Kernel::instance().getScheduler().allocateThreadId()
    );

    return new (tcb_mem) TCB(thread, true, queue_thread_fn, true);
}

} // namespace detail

class UntypedMemory {
private:
    std::uintptr_t phys_base_{0};
    std::size_t size_{0};
    std::size_t watermark_{0};
    bool is_device_{false};

public:
    UntypedMemory() = default;
    UntypedMemory(std::uintptr_t phys_base, std::size_t size,
                  void* cleanup_data = nullptr, void (*free_fn)(void*) = nullptr,
                  bool is_device = false, bool untyped = false)
        : phys_base_(phys_base), size_(size), watermark_(0), is_device_(is_device) {
        (void)cleanup_data; (void)free_fn; (void)untyped;
    }

    explicit UntypedMemory(Capability* slot) {
        if (auto ut = TypedCap<UntypedData>::from(slot)) {
            phys_base_ = ut->phys_base;
            size_      = ut->size_bytes;
            watermark_ = ut->watermark;
            is_device_ = ut->is_device != 0;
        }
    }

    void syncToSlot(Capability* slot) const {
        if (auto ut = TypedCap<UntypedData>::from(slot)) {
            ut->phys_base  = phys_base_;
            ut->size_bytes = size_;
            ut->watermark  = watermark_;
            ut->is_device  = is_device_ ? 1 : 0;
        }
    }

    std::uintptr_t physicalBase() const { return phys_base_; }
    std::size_t totalBytes() const { return size_; }
    std::size_t watermark() const { return watermark_; }
    std::size_t remainingBytes() const {
        return (watermark_ < size_) ? (size_ - watermark_) : 0;
    }
    std::size_t remainingPages() const { return remainingBytes() / 4096; }
    bool isDevice() const { return is_device_; }

    void release() {}

    void* allocateBytes(std::size_t bytes, std::size_t alignment, std::uintptr_t& out_phys) {
        return detail::untyped_bump_allocate(phys_base_, size_, watermark_, bytes, alignment, out_phys);
    }

    template <typename T, typename... Args>
    T* allocateObject(Args&&... args) {
        std::uintptr_t obj_phys = 0;
        void* obj_mem = allocateBytes(sizeof(T), alignof(T), obj_phys);
        if (!obj_mem) return nullptr;
        return new (obj_mem) T(static_cast<Args&&>(args)...);
    }

    TCB* retypeTCB(void (*queue_thread_fn)(Thread*) = nullptr) {
        std::uintptr_t block_phys = 0;
        void* block_mem = allocateBytes(TCB_BLOCK_SIZE, TCB_BLOCK_ALIGN, block_phys);
        return detail::construct_tcb_in_block(block_mem, queue_thread_fn);
    }

    CNode* retypeCNode(std::uint8_t size_bits) {
        if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) return nullptr;
        std::size_t count = 1ULL << size_bits;
        if (count > (SIZE_MAX - sizeof(CNode)) / sizeof(Capability)) return nullptr;
        std::size_t total_size = sizeof(CNode) + count * sizeof(Capability);
        std::uintptr_t obj_phys = 0;
        void* obj_mem = allocateBytes(total_size, 64, obj_phys);
        if (!obj_mem) return nullptr;
        return new (obj_mem) CNode(size_bits);
    }
};

inline void* untyped_allocate_bytes(Capability* slot, std::size_t bytes, std::size_t alignment, std::uintptr_t& out_phys) {
    auto ut = TypedCap<UntypedData>::from(slot);
    if (!ut) return nullptr;
    std::size_t watermark = ut->watermark;
    void* mem = detail::untyped_bump_allocate(
        ut->phys_base, ut->size_bytes, watermark, bytes, alignment, out_phys);
    if (mem) {
        ut->watermark = watermark;
    }
    return mem;
}

template <typename T, typename... Args>
inline T* untyped_allocate_object(Capability* slot, Args&&... args) {
    std::uintptr_t obj_phys = 0;
    void* obj_mem = untyped_allocate_bytes(slot, sizeof(T), alignof(T), obj_phys);
    if (!obj_mem) return nullptr;
    return new (obj_mem) T(static_cast<Args&&>(args)...);
}

inline TCB* untyped_retype_tcb(Capability* slot, void (*queue_thread_fn)(Thread*) = nullptr) {
    if (!slot || slot->type() != CapType::UntypedMemory) return nullptr;
    std::uintptr_t block_phys = 0;
    void* block_mem = untyped_allocate_bytes(slot, TCB_BLOCK_SIZE, TCB_BLOCK_ALIGN, block_phys);
    return detail::construct_tcb_in_block(block_mem, queue_thread_fn);
}

inline CNode* untyped_retype_cnode(Capability* slot, std::uint8_t size_bits) {
    if (!slot || slot->type() != CapType::UntypedMemory) return nullptr;
    if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) return nullptr;
    std::size_t count = 1ULL << size_bits;
    if (count > (SIZE_MAX - sizeof(CNode)) / sizeof(Capability)) return nullptr;
    std::size_t total_size = sizeof(CNode) + count * sizeof(Capability);
    std::uintptr_t obj_phys = 0;
    void* obj_mem = untyped_allocate_bytes(slot, total_size, 64, obj_phys);
    if (!obj_mem) return nullptr;
    return new (obj_mem) CNode(size_bits);
}

} // namespace oz
