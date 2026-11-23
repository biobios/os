#pragma once

#include <oz/Result.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include "syscall.hpp"
#include "cap_handle.hpp"
#include "vspace_manager.hpp"
#include <cstdint>
#include <cstddef>

namespace oz {

struct ProcessStartupInfo;

class IHeapBackingProvider {
public:
    virtual ~IHeapBackingProvider() = default;
    virtual Result<void*> acquire_pages(std::size_t pages) = 0;
    virtual void release_pages(void* vaddr, std::size_t pages) = 0;
};

// 1. 事前割り当て型 (PremappedProvider: サンドボックス・CLI向け)
class PremappedProvider : public IHeapBackingProvider {
public:
    constexpr PremappedProvider() = default;

    void init(std::uint64_t base, std::size_t size) noexcept {
        base_ = base;
        size_ = size;
        bump_offset_ = 0;
    }

    Result<void*> acquire_pages(std::size_t pages) override {
        std::size_t bytes = pages * 4096;
        if (base_ == 0 || bump_offset_ + bytes > size_) {
            return OzError::OutOfMemory;
        }
        void* ptr = reinterpret_cast<void*>(base_ + bump_offset_);
        bump_offset_ += bytes;
        return ptr;
    }

    void release_pages(void* /*vaddr*/, std::size_t /*pages*/) override {
        // 事前マップ領域はプロセス終了まで保持
    }

private:
    std::uint64_t base_{0};
    std::size_t   size_{0};
    std::size_t   bump_offset_{0};
};

// 2. 自律型 Untyped 駆動 (UntypedProvider: 特権・中核システムサーバー向け)
class UntypedProvider : public IHeapBackingProvider {
public:
    constexpr UntypedProvider()
        : untyped_(encode_cptr(CAP_UNTYPED, 12), false), heap_virt_(0x008000000000ULL) {}

    void init(std::uint64_t untyped_cptr = encode_cptr(CAP_UNTYPED, 12),
              std::uint64_t heap_virt_start = 0x008000000000ULL) noexcept {
        untyped_ = UntypedHandle::borrow(untyped_cptr);
        heap_virt_ = heap_virt_start;
    }

    Result<void*> acquire_pages(std::size_t pages) override {
        if (!untyped_.is_valid()) {
            return OzError::OutOfMemory;
        }

        std::uint32_t start_slot = g_slot_allocator.allocate_contiguous(pages);
        if (start_slot == CSpaceSlotAllocator::INVALID_SLOT) {
            return OzError::OutOfSlots;
        }

        int res = sys_untyped_retype_bulk(
            static_cast<std::uint32_t>(untyped_.cap()),
            ObjectType::Frame,
            0,
            0,
            start_slot,
            pages
        );
        if (res != 0) {
            g_slot_allocator.free(start_slot, pages);
            return to_oz_error(res);
        }

        std::uint64_t allocated_base = heap_virt_;
        for (std::size_t i = 0; i < pages; ++i) {
            std::uint32_t cur_slot = start_slot + static_cast<std::uint32_t>(i);
            int m_res = sys_vspace_map_with_pagetables(
                CAP_SELF_VSPACE,
                static_cast<std::uint32_t>(untyped_.cap()),
                cur_slot,
                allocated_base + i * 4096,
                0x01,
                4096
            );
            if (m_res != 0) {
                for (std::size_t k = 0; k < i; ++k) {
                    sys_cap_unmap(start_slot + static_cast<std::uint32_t>(k));
                }
                for (std::size_t k = 0; k < pages; ++k) {
                    sys_cap_delete(start_slot + static_cast<std::uint32_t>(k));
                }
                g_slot_allocator.free(start_slot, pages);
                return OzError::OutOfMemory;
            }
        }

        heap_virt_ += pages * 4096;
        return reinterpret_cast<void*>(allocated_base);
    }

    void release_pages(void* /*vaddr*/, std::size_t /*pages*/) override {
        // 必要に応じて将来のアンマップ・回収
    }

private:
    UntypedHandle untyped_{};
    std::uint64_t heap_virt_{0x008000000000ULL};
};

// 3. 外部要求型 (ManagedProvider: MemMan / 親プロセスへの要求)
class ManagedProvider : public IHeapBackingProvider {
public:
    constexpr ManagedProvider() = default;

    void init(std::uint64_t heap_virt_start = 0x008000000000ULL) noexcept {
        heap_virt_ = heap_virt_start;
    }

    Result<void*> acquire_pages(std::size_t /*pages*/) override {
        return OzError::OutOfMemory;
    }

    void release_pages(void* /*vaddr*/, std::size_t /*pages*/) override {}

private:
    std::uint64_t heap_virt_{0x008000000000ULL};
};

// 4. 定量バジェット循環型 (BudgetedArenaProvider)
class BudgetedArenaProvider : public IHeapBackingProvider {
public:
    constexpr BudgetedArenaProvider() = default;

    Result<void> init(UntypedHandle& untyped, std::size_t max_pages, std::uint64_t heap_virt = 0x008000000000ULL) {
        max_pages_ = max_pages;
        used_pages_ = 0;
        heap_virt_ = heap_virt;
        provider_.init(untyped.cptr(), heap_virt);
        return OzError::Success;
    }

    Result<void*> acquire_pages(std::size_t pages) override {
        if (used_pages_ + pages > max_pages_) {
            return OzError::OutOfMemory;
        }
        auto res = provider_.acquire_pages(pages);
        if (res.is_ok()) {
            used_pages_ += pages;
        }
        return res;
    }

    void release_pages(void* vaddr, std::size_t pages) override {
        provider_.release_pages(vaddr, pages);
    }

private:
    UntypedProvider provider_{};
    std::size_t     max_pages_{0};
    std::size_t     used_pages_{0};
    std::uint64_t   heap_virt_{0x008000000000ULL};
};

// ファイルスコープに配置されるプロバイダ実体への参照
extern PremappedProvider g_premapped_provider;
extern UntypedProvider   g_untyped_provider;
extern ManagedProvider   g_managed_provider;
extern IHeapBackingProvider* g_active_heap_provider;

inline void set_heap_provider(IHeapBackingProvider* provider) noexcept {
    if (provider) {
        g_active_heap_provider = provider;
    }
}

inline IHeapBackingProvider* get_heap_provider() noexcept {
    return g_active_heap_provider;
}

void init_default_heap_provider(const ProcessStartupInfo* info);

} // namespace oz
