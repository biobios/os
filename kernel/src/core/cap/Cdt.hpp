#pragma once

#include <oz/CapabilityTypes.hpp>
#include "utils/LockAnnotations.hpp"
#include "utils/Spinlock.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

namespace oz {

class CapSlot;
class RamObject;
struct CdtHeader;
struct CdtRoot;
struct CdtLink;
struct CdtNode;
struct RevokeBatch;
template <typename T>
    requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
struct CdtLeaf;
struct ObjectHeader;

namespace detail {
void cdt_insert_child(CdtHeader* parent, CdtLink* child);
void cdt_remove_and_reparent(CdtLink* target);
void cdt_revoke_children(CdtHeader* root);
struct CdtAccess {
    static void clear_fields(CdtNode* node) noexcept;
    template <typename T>
        requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
    static void clear_fields(CdtLeaf<T>* leaf) noexcept;
};
} // namespace detail

[[noreturn]] void kernel_panic(const char* msg);
void pt_table_shadow_release(CdtLink* link);
void pt_frame_shadow_release(CdtLink* link);
void io_pt_shadow_release(CdtLink* link);
void io_pt_frame_shadow_release(CdtLink* link);
void ram_member_link_release(CdtLink* link);
void ram_member_object_release_pinned(ObjectHeader* obj);
void revoke_ram_object_children_locked(ObjectHeader* ram_obj);
void release_cap_slot_node(CdtNode* node);
void release_dead_object(ObjectHeader* obj);
void destroy_dead_object(ObjectHeader* obj);
bool is_in_destruction_drain();

enum class KernelObjectKind : std::uint8_t {
    RamObject         = 0,
    PageTableObject   = 1,
    CNode             = 2,
    Endpoint          = 3,
    Notification      = 4,
    SchedNode         = 5,
    TCB               = 6,
    IOPageTableObject = 7,
};

constexpr bool is_bound_cap_type(CapType t) noexcept {
    switch (t) {
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundSchedCaller:
        case CapType::BoundSchedTcb:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::BoundIrqSched:
        case CapType::BoundCpuBaseSched:
        case CapType::BoundLegacyIrq:
        case CapType::BoundSendWaiter:
        case CapType::BoundRecvWaiter:
        case CapType::BoundNotifWaiter:
            return true;
        case CapType::Null:
        case CapType::Ram:
        case CapType::IOPort:
        case CapType::IRQHandler:
        case CapType::Frame:
        case CapType::PageTable:
        case CapType::RecvEndpoint:
        case CapType::SendEndpoint:
        case CapType::RecvNotification:
        case CapType::SchedNode:
        case CapType::TCB:
        case CapType::VSpace:
        case CapType::CNode:
        case CapType::Placeholder:
        case CapType::IOPageTable:
        case CapType::DeviceControl:
        case CapType::IommuGroup:
        case CapType::Device:
        case CapType::SendNotification:
        case CapType::CpuControl:
        case CapType::CpuCore:
        case CapType::PtTableShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::PtFrameShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            return false;
    }
    return false;
}

struct alignas(8) CdtHeader {
private:
    CapType       type_{CapType::Null}; // offset 0 (1B)
    RawByteSpinlock lock_{};            // offset 1 (1B): CapSlot lock / CdtRoot lock
    std::uint16_t aux_{0};              // offset 2 (2B): shadow pt_entry_index 等
    std::uint32_t rights_{0};           // offset 4 (4B): CapRights raw value

    friend struct CdtRoot;
    friend struct CdtLink;
    friend struct ObjectHeader;
    friend class CapSlot;

    RawByteSpinlock& raw_lock() noexcept OZ_RETURN_CAPABILITY(lock_) { return lock_; }
    const RawByteSpinlock& raw_lock() const noexcept OZ_RETURN_CAPABILITY(lock_) { return lock_; }

    void copy_metadata_from(const CdtHeader& other) noexcept {
        type_   = other.type_;
        aux_    = other.aux_;
        rights_ = other.rights_;
    }

    void clear_metadata() noexcept {
        type_   = CapType::Null;
        aux_    = 0;
        rights_ = 0;
    }

    void set_metadata(CapType t, std::uint16_t aux_val, std::uint32_t rights_raw) noexcept {
        type_   = t;
        aux_    = aux_val;
        rights_ = rights_raw;
    }

public:
    constexpr CdtHeader() noexcept = default;
    explicit constexpr CdtHeader(CapType t,
                                 std::uint16_t aux_val = 0,
                                 std::uint32_t rights_raw = 0) noexcept
        : type_(t), aux_(aux_val), rights_(rights_raw) {}
    CdtHeader(const CdtHeader&) = delete;
    CdtHeader& operator=(const CdtHeader&) = delete;
    CdtHeader(CdtHeader&&) = delete;
    CdtHeader& operator=(CdtHeader&&) = delete;
    ~CdtHeader() = default;

    CapType type() const noexcept { return type_; }
    void set_type(CapType t) noexcept { type_ = t; }

    std::uint16_t aux() const noexcept { return aux_; }
    void set_aux(std::uint16_t a) noexcept { aux_ = a; }
    std::size_t pt_shadow_index() const noexcept {
        return static_cast<std::size_t>(aux_);
    }

    CapRights rights() const noexcept {
        return CapRights::from_raw(rights_);
    }
    void set_rights(CapRights r) noexcept {
        rights_ = r.raw();
    }

    bool is_metadata_zero() const noexcept {
        return type_ == CapType::Null && aux_ == 0 && rights_ == 0;
    }

    bool is_null_node() const { return type() == CapType::Null; }
    bool is_cdt_root() const { return type() == CapType::CdtRoot; }
    bool is_ram_root() const { return type() == CapType::RamRoot; }
    bool is_ram_member() const { return type() == CapType::RamMember; }
    bool is_pt_table_shadow() const { return type() == CapType::PtTableShadow; }
    bool is_pt_frame_shadow() const { return type() == CapType::PtFrameShadow; }
    bool is_io_pt_shadow() const { return type() == CapType::IoPtShadow; }
    bool is_io_pt_frame_shadow() const { return type() == CapType::IoPtFrameShadow; }
    bool is_shadow_node() const {
        return is_pt_table_shadow() || is_pt_frame_shadow() ||
               is_io_pt_shadow() || is_io_pt_frame_shadow();
    }
    bool is_leaf_cdt_link() const {
        return is_shadow_node() || is_ram_member();
    }
    // 64B の CapSlot レイアウトを持たない CDT 専用ノードかを判定する
    // （Bound* 12 種は CapSlotOf<Bound*Data> 上に配置され release_cap_slot_node() で解放されるため対象外:
    //   BoundThreadVSpace, BoundThreadFaultEp, BoundThreadOwnSched, BoundSchedCallee,
    //   BoundSchedCaller, BoundSchedTcb, BoundIrqSched, BoundIommuGroupIoas, BoundDeviceIrq,
    //   BoundSendWaiter, BoundRecvWaiter, BoundNotifWaiter）
    bool is_internal_cdt_node() const {
        switch (type()) {
            case CapType::PtTableShadow:
            case CapType::RamRoot:
            case CapType::IoPtShadow:
            case CapType::PtFrameShadow:
            case CapType::CdtRoot:
            case CapType::RamMember:
            case CapType::IoPtFrameShadow:
                return true;
            case CapType::Null:
            case CapType::Ram:
            case CapType::IOPort:
            case CapType::IRQHandler:
            case CapType::Frame:
            case CapType::PageTable:
            case CapType::RecvEndpoint:
            case CapType::SendEndpoint:
            case CapType::RecvNotification:
            case CapType::SchedNode:
            case CapType::TCB:
            case CapType::VSpace:
            case CapType::CNode:
            case CapType::Placeholder:
            case CapType::IOPageTable:
            case CapType::DeviceControl:
            case CapType::IommuGroup:
            case CapType::Device:
            case CapType::SendNotification:
            case CapType::BoundThreadVSpace:
            case CapType::BoundThreadFaultEp:
            case CapType::BoundThreadOwnSched:
            case CapType::BoundSchedCallee:
            case CapType::BoundSchedCaller:
            case CapType::BoundSchedTcb:
            case CapType::BoundIommuGroupIoas:
            case CapType::BoundDeviceIrq:
            case CapType::BoundIrqSched:
            case CapType::BoundSendWaiter:
            case CapType::BoundRecvWaiter:
            case CapType::BoundNotifWaiter:
            case CapType::CpuControl:
            case CapType::CpuCore:
            case CapType::BoundCpuBaseSched:
            case CapType::BoundLegacyIrq:
                return false;
        }
        return false;
    }
};
static_assert(sizeof(CdtHeader) == 8 && alignof(CdtHeader) == 8 &&
              __is_standard_layout(CdtHeader) && __is_trivially_destructible(CdtHeader));

struct alignas(8) CdtRoot {
    CdtHeader header_{CapType::CdtRoot}; // offset 0 (8B)
    CdtLink*  child_{nullptr};           // offset 8 (8B)

    constexpr CdtRoot() = default;
    CdtRoot(const CdtRoot&) = delete;
    CdtRoot& operator=(const CdtRoot&) = delete;
    CdtRoot(CdtRoot&&) = delete;
    CdtRoot& operator=(CdtRoot&&) = delete;
    ~CdtRoot() = default;

    CdtHeader* cdt_header() { return &header_; }
    const CdtHeader* cdt_header() const { return &header_; }

    ByteSpinlockRef<LockClass::CdtRoot> cdt_lock() noexcept {
        if (!header_.is_cdt_root()) {
            kernel_panic("CdtRoot::cdt_lock: header is not CdtRoot");
        }
        return ByteSpinlockRef<LockClass::CdtRoot>(header_.raw_lock());
    }

    CdtLink* first_child() const { return child_; }
    void set_first_child(CdtLink* c) { child_ = c; }

    [[nodiscard]] CdtNode create_child_node(CapType node_type, std::uint16_t aux_val = 0);
    [[nodiscard]] CdtNode create_child_node(CapType node_type, CapRights rights, std::uint16_t aux_val = 0);

    template <typename T>
        requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
    [[nodiscard]] CdtLeaf<T> create_child_leaf(CapType node_type, std::uint16_t aux_val, T val);

    void revoke_children();
};
static_assert(sizeof(CdtRoot) == 16 && alignof(CdtRoot) == 8 &&
              __is_standard_layout(CdtRoot) && __is_trivially_destructible(CdtRoot));
static_assert(__builtin_offsetof(CdtRoot, header_) == 0 &&
              __builtin_offsetof(CdtRoot, child_) == 8);

struct alignas(8) CdtLink {
    static constexpr std::uintptr_t PREV_IS_PARENT = 1u;
    static constexpr std::uintptr_t PREV_PTR_MASK  = ~std::uintptr_t{1u};

    CdtHeader      header_{};              // offset 0  (8B)
    std::uintptr_t prev_tagged_{0};        // offset 8  (8B): bit0==1 -> CdtHeader* (親), bit0==0 -> CdtLink* (前の兄弟), 0 -> 未リンク
    CdtLink*       next_sibling_{nullptr}; // offset 16 (8B)

    CdtLink() = default;
    CdtLink(const CdtLink&) = delete;
    CdtLink& operator=(const CdtLink&) = delete;
    CdtLink(CdtLink&& other) noexcept { move_link_from(other); }
    CdtLink& operator=(CdtLink&& other) noexcept {
        if (this == &other) return *this;
        if (!is_null_node() || is_linked()) {
            kernel_panic("CdtLink::operator=: target is not null/unlinked");
        }
        move_link_from(other);
        return *this;
    }
    ~CdtLink() {
        if (!is_null_node() || is_linked()) {
            kernel_panic("~CdtLink: destroyed while non-null or linked");
        }
    }

    bool is_linked() const noexcept { return prev_tagged_ != 0; }
    bool prev_is_parent() const noexcept { return (prev_tagged_ & PREV_IS_PARENT) != 0; }
    bool prev_is_sibling() const noexcept { return prev_tagged_ != 0 && (prev_tagged_ & PREV_IS_PARENT) == 0; }
    CdtHeader* prev_as_parent() const noexcept {
        return prev_is_parent() ? reinterpret_cast<CdtHeader*>(prev_tagged_ & PREV_PTR_MASK) : nullptr;
    }
    CdtLink* prev_as_sibling() const noexcept {
        return prev_is_sibling() ? reinterpret_cast<CdtLink*>(prev_tagged_) : nullptr;
    }
    std::uintptr_t raw_prev_tagged() const noexcept { return prev_tagged_; }

    void set_prev_parent(CdtHeader* p) noexcept {
        if (!p) {
            prev_tagged_ = 0;
            return;
        }
        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(p);
        if ((addr & PREV_IS_PARENT) != 0) {
            kernel_panic("CdtLink::set_prev_parent: unaligned parent header");
        }
        prev_tagged_ = addr | PREV_IS_PARENT;
    }
    void set_prev_sibling(CdtLink* s) noexcept {
        if (!s) {
            prev_tagged_ = 0;
            return;
        }
        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(s);
        if ((addr & PREV_IS_PARENT) != 0) {
            kernel_panic("CdtLink::set_prev_sibling: unaligned sibling link");
        }
        prev_tagged_ = addr;
    }
    void set_raw_prev_tagged(std::uintptr_t raw) noexcept { prev_tagged_ = raw; }
    void clear_prev() noexcept { prev_tagged_ = 0; }

    CdtHeader* resolve_parent() const noexcept {
        if (prev_tagged_ == 0) return nullptr;
        const CdtLink* cur = this;
        while (!cur->prev_is_parent()) {
            cur = cur->prev_as_sibling();
            if (!cur) return nullptr;
        }
        return cur->prev_as_parent();
    }

    CdtLink* next_sibling() const { return next_sibling_; }
    void set_next_sibling(CdtLink* s) { next_sibling_ = s; }

    CapType type() const { return header_.type(); }
    void set_type(CapType t) { header_.set_type(t); }
    std::uint16_t aux() const { return header_.aux(); }
    std::size_t pt_shadow_index() const { return header_.pt_shadow_index(); }
    CapRights rights() const { return header_.rights(); }
    void set_rights(CapRights r) { header_.set_rights(r); }
    bool is_metadata_zero() const noexcept { return header_.is_metadata_zero(); }

    bool is_null_node() const { return header_.is_null_node(); }
    bool is_cdt_root() const { return header_.is_cdt_root(); }
    bool is_ram_root() const { return header_.is_ram_root(); }
    bool is_ram_member() const { return header_.is_ram_member(); }
    bool is_pt_table_shadow() const { return header_.is_pt_table_shadow(); }
    bool is_pt_frame_shadow() const { return header_.is_pt_frame_shadow(); }
    bool is_io_pt_shadow() const { return header_.is_io_pt_shadow(); }
    bool is_io_pt_frame_shadow() const { return header_.is_io_pt_frame_shadow(); }
    bool is_shadow_node() const { return header_.is_shadow_node(); }
    bool is_leaf_cdt_link() const { return header_.is_leaf_cdt_link(); }
    bool is_internal_cdt_node() const { return header_.is_internal_cdt_node(); }

private:
    friend struct CdtRoot;
    friend struct CdtNode;
    friend struct ObjectHeader;
    friend class CapSlot;
    template <typename T>
        requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
    friend struct CdtLeaf;
    friend struct detail::CdtAccess;

    void clear_fields() noexcept {
        header_.clear_metadata();
        prev_tagged_ = 0;
        next_sibling_ = nullptr;
    }

    void init_internal_link(CapType node_type, std::uint16_t aux_val = 0) noexcept {
        prev_tagged_ = 0;
        next_sibling_ = nullptr;
        header_.set_metadata(node_type, aux_val, 0);
    }

    void set_metadata(CapType node_type, CapRights rights, std::uint16_t aux_val = 0) noexcept {
        header_.set_metadata(node_type, aux_val, rights.raw());
    }

    void move_link_from(CdtLink& other) noexcept;
};
static_assert(sizeof(CdtLink) == 24 && alignof(CdtLink) == 8 && __is_standard_layout(CdtLink));
static_assert(__builtin_offsetof(CdtLink, header_) == 0 &&
              __builtin_offsetof(CdtLink, prev_tagged_) == 8 &&
              __builtin_offsetof(CdtLink, next_sibling_) == 16);
static_assert(alignof(CdtHeader) >= 8 && alignof(CdtLink) >= 8);

struct ObjectHeader {
    ObjectHeader*                 next_dead_{nullptr};  // 8B: 破棄キュー次ノード（タグなし純粋ポインタ）
    RamObject*                    owner_ram_{nullptr};  // 8B: 親 RamObject（Reset 回収待機用）
    std::atomic<std::uint32_t>    ref_count_{1};        // 4B: アトミック参照カウント
    KernelObjectKind              kind_{};              // 1B: 生存中・破棄中とも有効なオブジェクト種別
    [[maybe_unused]] std::uint8_t pad_[3]{0};           // 3B: 明示パディング
    CdtRoot                       cap_cdt_root_{};      // 16B: オブジェクト固有の Rank 6 CDT ルート
    CdtLink                       ram_member_link_{};   // 24B: owner_ram_->children_root_ 内リーフリンク

    explicit ObjectHeader(KernelObjectKind k) : kind_(k) {}

    KernelObjectKind kind() const { return kind_; }
    RamObject* owner_ram() const noexcept { return owner_ram_; }
    void set_owner_ram(RamObject* owner) noexcept { owner_ram_ = owner; }

    CdtRoot* cdt_root_ptr() noexcept { return &cap_cdt_root_; }
    const CdtRoot* cdt_root_ptr() const noexcept { return &cap_cdt_root_; }
    ByteSpinlockRef<LockClass::CdtRoot> cdt_lock() noexcept {
        return cap_cdt_root_.cdt_lock();
    }

    CdtLink* ram_member_link() noexcept { return &ram_member_link_; }
    const CdtLink* ram_member_link() const noexcept { return &ram_member_link_; }
    void init_ram_member_link() noexcept {
        ram_member_link_.init_internal_link(CapType::RamMember, 0);
    }
    static ObjectHeader* from_ram_member_link(CdtLink* link) noexcept {
        if (!link) return nullptr;
        return std::launder(reinterpret_cast<ObjectHeader*>(
            reinterpret_cast<std::uintptr_t>(link) - __builtin_offsetof(ObjectHeader, ram_member_link_)));
    }

    void add_ref() {
        std::uint32_t prev = ref_count_.fetch_add(1, std::impl::memory_order::relaxed);
        if (prev == 0 || prev == 0xFFFFFFFFu) {
            kernel_panic("ObjectHeader: ref_count invalid in add_ref");
        }
    }
    bool try_add_ref() noexcept {
        std::uint32_t cur = ref_count_.load(std::impl::memory_order::relaxed);
        while (cur != 0 && cur != 0xFFFFFFFFu) {
            if (ref_count_.compare_exchange_weak(
                    cur, cur + 1,
                    std::impl::memory_order::acq_rel,
                    std::impl::memory_order::relaxed)) {
                return true;
            }
        }
        return false;
    }
    bool release_ref() {
        std::uint32_t prev = ref_count_.fetch_sub(1, std::impl::memory_order::acq_rel);
        if (prev == 0) {
            kernel_panic("ObjectHeader: ref_count underflow");
        }
        return prev == 1;
    }
    void release() {
        if (release_ref()) {
            release_dead_object(this);
        }
    }
    std::uint32_t get_ref_count() const {
        return ref_count_.load(std::impl::memory_order::relaxed);
    }
};
static_assert(sizeof(ObjectHeader) == 64, "ObjectHeader must be 64 bytes");
static_assert(__builtin_offsetof(ObjectHeader, cap_cdt_root_) == 24);
static_assert(__builtin_offsetof(ObjectHeader, ram_member_link_) == 40);

template <typename T>
    requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
struct alignas(8) CdtLeaf {
    CdtLink link_{}; // offset 0  (24B)
    T       data_{}; // offset 24 (<= 8B)

    CdtLeaf() = default;
    CdtLeaf(const CdtLeaf&) = delete;
    CdtLeaf& operator=(const CdtLeaf&) = delete;
    CdtLeaf(CdtLeaf&& other) noexcept
        : link_(std::move(other.link_)), data_(std::move(other.data_)) {
        other.data_ = T{};
    }
    CdtLeaf& operator=(CdtLeaf&& other) noexcept {
        if (this == &other) return *this;
        if (!is_null_node() || is_linked()) {
            reset();
        }
        if (!other.is_null_node() || other.is_linked()) {
            data_ = other.take_data();
            link_ = std::move(other.link_);
        }
        return *this;
    }
    ~CdtLeaf() {
        if (!is_null_node() || is_linked()) {
            reset();
        }
    }

    CdtLink* cdt_link() { return &link_; }
    const CdtLink* cdt_link() const { return &link_; }

    bool is_linked() const noexcept { return link_.is_linked(); }
    bool prev_is_parent() const noexcept { return link_.prev_is_parent(); }
    bool prev_is_sibling() const noexcept { return link_.prev_is_sibling(); }
    CdtHeader* prev_as_parent() const noexcept { return link_.prev_as_parent(); }
    CdtLink* prev_as_sibling() const noexcept { return link_.prev_as_sibling(); }
    CdtHeader* resolve_parent() const noexcept { return link_.resolve_parent(); }
    CdtLink* next_sibling() const { return link_.next_sibling(); }
    CapType type() const { return link_.type(); }
    std::uint16_t aux() const { return link_.aux(); }
    std::size_t pt_shadow_index() const { return link_.pt_shadow_index(); }

    bool is_pt_table_shadow() const { return link_.is_pt_table_shadow(); }
    bool is_pt_frame_shadow() const { return link_.is_pt_frame_shadow(); }
    bool is_io_pt_shadow() const { return link_.is_io_pt_shadow(); }
    bool is_io_pt_frame_shadow() const { return link_.is_io_pt_frame_shadow(); }
    bool is_shadow_node() const { return link_.is_shadow_node(); }
    bool is_internal_cdt_node() const { return link_.is_internal_cdt_node(); }
    bool is_null_node() const { return link_.is_null_node(); }

    T& data() { return data_; }
    const T& data() const { return data_; }
    T take_data() {
        T val = std::move(data_);
        data_ = T{};
        return val;
    }

    void reset() {
        detail::cdt_remove_and_reparent(&link_);
    }

private:
    friend struct CdtRoot;
    friend struct CdtNode;
    friend struct detail::CdtAccess;

    void clear_fields() noexcept {
        link_.clear_fields();
        data_ = T{};
    }
};
static_assert(sizeof(CdtLeaf<void*>) == 32 && alignof(CdtLeaf<void*>) == 8 &&
              __is_standard_layout(CdtLeaf<void*>));
static_assert(__builtin_offsetof(CdtLeaf<void*>, link_) == 0);

struct alignas(8) CdtNode {
    CdtLink  link_{};         // offset 0  (24B)
    CdtLink* child_{nullptr}; // offset 24 (8B)

    CdtNode() = default;
    CdtNode(const CdtNode&) = delete;
    CdtNode& operator=(const CdtNode&) = delete;
    CdtNode(CdtNode&& other) noexcept;
    CdtNode& operator=(CdtNode&& other) noexcept;
    ~CdtNode() {
        if (!is_null_node() || is_linked()) {
            reset();
        }
    }

    CdtHeader* cdt_header() { return &link_.header_; }
    const CdtHeader* cdt_header() const { return &link_.header_; }
    CdtLink* cdt_link() { return &link_; }
    const CdtLink* cdt_link() const { return &link_; }

    bool is_linked() const noexcept { return link_.is_linked(); }
    bool prev_is_parent() const noexcept { return link_.prev_is_parent(); }
    bool prev_is_sibling() const noexcept { return link_.prev_is_sibling(); }
    CdtHeader* prev_as_parent() const noexcept { return link_.prev_as_parent(); }
    CdtLink* prev_as_sibling() const noexcept { return link_.prev_as_sibling(); }
    CdtHeader* resolve_parent() const noexcept { return link_.resolve_parent(); }
    CdtLink* next_sibling() const { return link_.next_sibling(); }
    void set_next_sibling(CdtLink* s) { link_.set_next_sibling(s); }
    CdtLink* first_child() const { return child_; }
    void set_first_child(CdtLink* c) { child_ = c; }

    CapType type() const { return link_.type(); }
    bool is_metadata_zero() const noexcept { return link_.is_metadata_zero(); }

    bool is_ram_root() const { return link_.is_ram_root(); }
    bool is_internal_cdt_node() const { return link_.is_internal_cdt_node(); }
    bool is_null_node() const { return link_.is_null_node(); }

    [[nodiscard]] static CdtNode create_rootless(CapType node_type, std::uint16_t aux_val = 0);
    [[nodiscard]] static CdtNode create_rootless(CapType node_type, CapRights rights, std::uint16_t aux_val = 0);

    [[nodiscard]] CdtNode create_child_node(CapType node_type, std::uint16_t aux_val = 0);
    [[nodiscard]] CdtNode create_child_node(CapType node_type, CapRights rights, std::uint16_t aux_val = 0);

    template <typename T>
        requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
    [[nodiscard]] CdtLeaf<T> create_child_leaf(CapType node_type, std::uint16_t aux_val, T val);

    void reset();
    void revoke_children();
    bool is_descendant_of(const CdtNode& ancestor) const;

private:
    friend struct CdtRoot;
    friend struct detail::CdtAccess;

    void clear_fields() noexcept {
        link_.clear_fields();
        child_ = nullptr;
    }

    void move_node_from(CdtNode& other) noexcept;
};
static_assert(sizeof(CdtNode) == 32 && alignof(CdtNode) == 8 && __is_standard_layout(CdtNode));
static_assert(__builtin_offsetof(CdtNode, link_) == 0 &&
              __builtin_offsetof(CdtNode, child_) == 24);

namespace detail {

inline void CdtAccess::clear_fields(CdtNode* node) noexcept {
    if (node) {
        node->clear_fields();
    }
}

template <typename T>
    requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
inline void CdtAccess::clear_fields(CdtLeaf<T>* leaf) noexcept {
    if (leaf) {
        leaf->clear_fields();
    }
}

void cdt_clear_link_fields(CdtLink* link) noexcept;
void cdt_unlink_only(CdtLink* target) noexcept;
void cdt_splice_children_to_revoke_root(CdtHeader* root) noexcept;
std::size_t cdt_collect_preorder_revoke_batch_locked(CdtHeader* parent, RevokeBatch& batch) noexcept;
void cdt_release_revoke_batch_and_drain(RevokeBatch& batch);
void cdt_drain_if_not_in_drain();
void cdt_enqueue_pending_revoke_object(ObjectHeader* obj);

} // namespace detail

template <typename T>
    requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
[[nodiscard]] inline CdtLeaf<T> CdtRoot::create_child_leaf(CapType node_type, std::uint16_t aux_val, T val) {
    if (node_type == CapType::Null) {
        kernel_panic("CdtRoot::create_child_leaf: CapType::Null is forbidden");
    }
    CdtLeaf<T> leaf{};
    leaf.link_.init_internal_link(node_type, aux_val);
    if (!leaf.is_shadow_node()) {
        kernel_panic("CdtRoot::create_child_leaf: node_type must be a shadow node");
    }
    leaf.data_ = std::move(val);
    detail::cdt_insert_child(cdt_header(), leaf.cdt_link());
    return leaf;
}

template <typename T>
    requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
[[nodiscard]] inline CdtLeaf<T> CdtNode::create_child_leaf(CapType node_type, std::uint16_t aux_val, T val) {
    if (node_type == CapType::Null) {
        kernel_panic("CdtNode::create_child_leaf: CapType::Null is forbidden");
    }
    CdtLeaf<T> leaf{};
    leaf.link_.init_internal_link(node_type, aux_val);
    if (!leaf.is_shadow_node()) {
        kernel_panic("CdtNode::create_child_leaf: node_type must be a shadow node");
    }
    leaf.data_ = std::move(val);
    detail::cdt_insert_child(cdt_header(), leaf.cdt_link());
    return leaf;
}

inline bool CdtNode::is_descendant_of(const CdtNode& ancestor) const {
    const CdtHeader* anc_hdr = ancestor.cdt_header();
    if (cdt_header() == anc_hdr) return true;
    const CdtHeader* cur = resolve_parent();
    while (cur != nullptr) {
        if (cur == anc_hdr) return true;
        if (cur->is_cdt_root()) return false;
        cur = reinterpret_cast<const CdtNode*>(cur)->resolve_parent();
    }
    return false;
}

template <typename ShadowLeafT>
struct ShadowSlotArray {
    static_assert(sizeof(ShadowLeafT) == 32, "ShadowLeafT must be 32 bytes");
    static_assert(__is_standard_layout(ShadowLeafT), "ShadowLeafT must be standard-layout");
    ShadowLeafT slots[512];
};

template <typename HwTable, typename ShadowLeafT>
struct alignas(4096) ShadowedTableBody {
    HwTable                      hw;      // +0x0000 .. +0x0FFF (4 KiB)
    ShadowSlotArray<ShadowLeafT> shadow;  // +0x1000 .. +0x4FFF (16 KiB)

    static constexpr std::uintptr_t SHADOW_OFFSET = sizeof(HwTable);
    static constexpr std::size_t    BODY_SIZE     = sizeof(HwTable) + sizeof(ShadowSlotArray<ShadowLeafT>);
    static constexpr std::size_t    BODY_PAGES    = BODY_SIZE / 4096ULL;

    static HwTable* hw_from_shadow_node(ShadowLeafT* node, std::size_t idx) {
        static_assert(sizeof(HwTable) == 4096 && alignof(HwTable) == 4096);
        static_assert(__is_standard_layout(HwTable));
        static_assert(__is_standard_layout(ShadowedTableBody));
        static_assert(__builtin_offsetof(ShadowedTableBody, hw) == 0);
        static_assert(__builtin_offsetof(ShadowedTableBody, shadow) == 0x1000);
        static_assert(sizeof(ShadowedTableBody) == 0x5000);

        ShadowLeafT* shadow_base = node - idx;
        auto* body = std::launder(reinterpret_cast<ShadowedTableBody*>(
            reinterpret_cast<std::uintptr_t>(shadow_base)
            - __builtin_offsetof(ShadowedTableBody, shadow)));
        return &body->hw;
    }
};

struct CdtParentPtr {
    CdtHeader* header{nullptr};

    constexpr CdtParentPtr() = default;
    constexpr CdtParentPtr(std::nullptr_t) : header(nullptr) {}
    CdtParentPtr(CdtRoot* r) : header(r ? r->cdt_header() : nullptr) {}
    CdtParentPtr(CdtNode* n) : header(n ? n->cdt_header() : nullptr) {}

    explicit constexpr operator bool() const { return header != nullptr; }

    [[nodiscard]] CdtNode create_child_node(CapType node_type, std::uint16_t aux_val = 0) const;
    [[nodiscard]] CdtNode create_child_node(CapType node_type, CapRights rights, std::uint16_t aux_val = 0) const;

    template <typename T>
        requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
    [[nodiscard]] CdtLeaf<T> create_child_leaf(CapType node_type, std::uint16_t aux_val, T val) const {
        if (!header) {
            kernel_panic("CdtParentPtr::create_child_leaf: null parent");
        }
        if (header->is_cdt_root()) {
            return reinterpret_cast<CdtRoot*>(header)->create_child_leaf<T>(node_type, aux_val, std::move(val));
        }
        return reinterpret_cast<CdtNode*>(header)->create_child_leaf<T>(node_type, aux_val, std::move(val));
    }
};

inline constexpr std::size_t REVOKE_BATCH_CAPACITY = 32;

struct RevokeBatchEntry {
    CdtLink*      node{nullptr};
    ObjectHeader* pinned_obj{nullptr};
    CapType       observed_type{CapType::Null};
};

struct RevokeBatch {
    RevokeBatchEntry entries[REVOKE_BATCH_CAPACITY]{};
    std::size_t      count{0};

    bool empty() const noexcept { return count == 0; }
    bool full() const noexcept { return count >= REVOKE_BATCH_CAPACITY; }
    void clear() noexcept { count = 0; }
    void push(CdtLink* node) noexcept {
        if (count < REVOKE_BATCH_CAPACITY && node != nullptr) {
            entries[count++] = {node, nullptr, node->type()};
        }
    }
    void push_ram_member(ObjectHeader* obj) noexcept {
        if (count < REVOKE_BATCH_CAPACITY && obj != nullptr) {
            entries[count++] = {nullptr, obj, CapType::RamMember};
        }
    }
};

} // namespace oz
