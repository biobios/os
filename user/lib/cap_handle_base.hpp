#pragma once

#include <oz/SyscallNumbers.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/IPCProtocol.hpp>
#include <oz/Result.hpp>
#include "cspace_allocator.hpp"
#include "syscall.hpp"
#include <cstdint>
#include <cstddef>
#include <utility>

namespace oz {

// ============================================================================
// Base Capability Handle (RAII / Non-owning capability reference)
// ============================================================================

class CapHandle {
protected:
    std::uint64_t cptr_{0};       // 正規化された自己終了型 cptr (または生スロット番号)
    bool          owning_{false}; // 所有権フラグ (true の場合デストラクタで削除 & スロット返却)

public:
    constexpr CapHandle() = default;
    constexpr explicit CapHandle(std::uint64_t cptr, bool owning = false)
        : cptr_(cptr), owning_(owning) {}

    ~CapHandle() {
        reset();
    }

    // 所有権ファクトリ (正規化 cptr を受領)
    static CapHandle borrow(std::uint64_t cptr) noexcept {
        return CapHandle(cptr, false);
    }
    static CapHandle own(std::uint64_t cptr) noexcept {
        return CapHandle(cptr, true);
    }

    // Root CNode スロットインデックス (0..4095, depth=12) からのヘルパーファクトリ
    static CapHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return CapHandle(encode_cptr(slot, 12), false);
    }
    static CapHandle own_root_slot(std::uint32_t slot) noexcept {
        return CapHandle(encode_cptr(slot, 12), true);
    }

    // コピー禁止 (一意所有権)
    CapHandle(const CapHandle&) = delete;
    CapHandle& operator=(const CapHandle&) = delete;

    // ムーブセマンティクス
    CapHandle(CapHandle&& other) noexcept
        : cptr_(other.cptr_), owning_(other.owning_) {
        other.cptr_ = 0;
        other.owning_ = false;
    }

    CapHandle& operator=(CapHandle&& other) noexcept {
        if (this != &other) {
            reset();
            cptr_ = other.cptr_;
            owning_ = other.owning_;
            other.cptr_ = 0;
            other.owning_ = false;
        }
        return *this;
    }

    bool is_valid() const noexcept {
        return cptr_ != CPTR_NULL && cptr_ != INVALID_CAP_ID;
    }
    bool is_owning() const noexcept { return owning_; }
    explicit operator bool() const noexcept { return is_valid(); }

    std::uint64_t cptr() const noexcept { return cptr_; }

    // Root CNode (depth == 12) のスロット番号 (0..4095) 取得専用。
    // 多段 CPtr (depth != 12) に対する上位ビット切り詰めを防ぐため、
    // depth != 12 または範囲外の場合は INVALID_CAP_ID を返す (フル CPtr は cptr() を使用)。
    std::uint32_t root_slot() const noexcept {
        if (cptr_ == CPTR_NULL) return 0;
        if (cptr_ < CSpaceSlotAllocator::MAX_SLOTS) return static_cast<std::uint32_t>(cptr_);
        DecodedCptr dec = decode_cptr(cptr_);
        if (dec.is_valid && dec.depth == 12 && dec.address < CSpaceSlotAllocator::MAX_SLOTS) {
            return static_cast<std::uint32_t>(dec.address);
        }
        return INVALID_CAP_ID;
    }

    // Legacy alias for root_slot(): Root CNode (depth == 12) スロット番号取得専用。
    std::uint32_t cap() const noexcept {
        return root_slot();
    }

    std::uint64_t release() noexcept {
        owning_ = false;
        std::uint64_t res = cptr_;
        cptr_ = 0;
        return res;
    }

    void reset(std::uint64_t new_cptr = 0, bool new_owning = false) noexcept {
        if (this->cptr_ == new_cptr) {
            this->owning_ = new_owning;
            return;
        }
        if (owning_ && is_valid() && cptr_ != CPTR_ROOT) {
            std::uint64_t norm_cptr = to_root_cptr(cptr_);
            DecodedCptr decoded = decode_cptr(norm_cptr);

            // 1. システム予約領域 (スロット 0..249: CAP_SELF_VSPACE, UNTYPED 等) に対する誤削除を防止
            bool is_reserved = (decoded.is_valid && decoded.depth == 12 &&
                                decoded.address < CSpaceSlotAllocator::DYNAMIC_START);
            if (!is_reserved) {
                sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Delete), norm_cptr);
            }

            // 2. Root CNode (depth == 12) の動的払い出しスロット領域 (250..4095) であればビットマップへ返却
            if (decoded.is_valid && decoded.depth == 12) {
                if (decoded.address >= CSpaceSlotAllocator::DYNAMIC_START &&
                    decoded.address < CSpaceSlotAllocator::MAX_SLOTS) {
                    g_slot_allocator.free(static_cast<std::uint32_t>(decoded.address));
                }
            }
        }
        cptr_ = new_cptr;
        owning_ = new_owning;
    }

    std::int64_t derive(std::uint64_t dest_cptr, std::uint32_t rights,
                        std::uint64_t badge = 0, std::uint64_t parent_cptr = 0,
                        std::uint64_t badge_hi = 0) const {
        if (!is_valid()) return SYS_ERR_INVALID_CPTR;
        if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        bool is_self = (parent_cptr == 0 || parent_cptr == cptr_);
        IpcSendCapMode mode = is_self ? IpcSendCapMode::NONE : IpcSendCapMode::COPY_REVOKE;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, mode),
                                  cptr_,
                                  static_cast<std::uint64_t>(GENERIC_OP_DERIVE),
                                  rights,
                                  badge,
                                  badge_hi, 0,
                                  is_self ? 0 : to_root_cptr(parent_cptr),
                                  to_root_cptr(dest_cptr));
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }
};

static_assert(sizeof(CapHandle) == 16, "CapHandle must be 16 bytes without vptr");
static_assert(!__is_polymorphic(CapHandle), "CapHandle must be non-polymorphic");

// CRTP mixin providing common factory methods without duplicating one-liners per derived handle.
template <typename Derived, typename Base = CapHandle>
class CapHandleMixin : public Base {
public:
    using Base::Base;
    constexpr CapHandleMixin() = default;
    explicit CapHandleMixin(CapHandle&& h) noexcept : Base(std::move(h)) {}
    ~CapHandleMixin() = default;

    CapHandleMixin(const CapHandleMixin&) = delete;
    CapHandleMixin& operator=(const CapHandleMixin&) = delete;
    CapHandleMixin(CapHandleMixin&&) noexcept = default;
    CapHandleMixin& operator=(CapHandleMixin&&) noexcept = default;

    static Derived borrow(std::uint64_t cptr) noexcept {
        return Derived(cptr, false);
    }
    static Derived own(std::uint64_t cptr) noexcept {
        return Derived(cptr, true);
    }
    static Derived borrow_root_slot(std::uint32_t slot) noexcept {
        return Derived(encode_cptr(slot, 12), false);
    }
    static Derived own_root_slot(std::uint32_t slot) noexcept {
        return Derived(encode_cptr(slot, 12), true);
    }
    static Derived from(std::uint64_t cptr) noexcept {
        return Derived(cptr, false);
    }
};

} // namespace oz
