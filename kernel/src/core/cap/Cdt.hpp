#pragma once

#include <oz/CapabilityTypes.hpp>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

namespace oz {

struct CdtHeader;
struct CdtRoot;
struct CdtLink;
struct CdtNode;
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

struct ObjectHeader {
    ObjectHeader*    next_dead_{nullptr}; // 8B: 破棄キュー次ノード（タグなし純粋ポインタ）
    std::uint32_t    ref_count_{1};       // 4B: 参照カウント
    KernelObjectKind kind_{};             // 1B: 生存中・破棄中とも有効なオブジェクト種別
    [[maybe_unused]] std::uint8_t pad_[3]{0}; // 3B: 明示パディング

    explicit ObjectHeader(KernelObjectKind k) : kind_(k) {}

    KernelObjectKind kind() const { return kind_; }
    void add_ref() {
        if (ref_count_ == 0xFFFFFFFFu) kernel_panic("ObjectHeader: ref_count overflow");
        ++ref_count_;
    }
    bool release_ref() {
        if (ref_count_ == 0) kernel_panic("ObjectHeader: ref_count underflow");
        return --ref_count_ == 0;
    }
    void release() {
        if (release_ref()) {
            release_dead_object(this);
        }
    }
    std::uint32_t get_ref_count() const { return ref_count_; }
};
static_assert(sizeof(ObjectHeader) == 16, "ObjectHeader must be 16 bytes");

struct alignas(8) CdtHeader {
    std::uint64_t flags_{0};
    //   [7:0]   CapType (PtTableShadow / RamRoot / IoPtShadow / PtFrameShadow / CdtRoot を含む)
    //   [15:8]  reserved (未使用)
    //   [31:16] aux (シャドウノードの pt_entry_index 0..511 等)
    //   [63:32] CapRights (CapSlot / CapSlotOf のみ使用)

    std::uint64_t flags() const { return flags_; }
    void set_flags(std::uint64_t f) { flags_ = f; }

    CapType type() const { return static_cast<CapType>(flags_ & 0xFFULL); }
    void set_type(CapType t) {
        flags_ = (flags_ & ~0xFFULL) | static_cast<std::uint8_t>(t);
    }

    std::uint16_t aux() const {
        return static_cast<std::uint16_t>((flags_ >> 16) & 0xFFFFULL);
    }
    std::size_t pt_shadow_index() const {
        return static_cast<std::size_t>(aux());
    }

    CapRights rights() const {
        return CapRights::from_raw(static_cast<std::uint32_t>((flags_ >> 32) & 0xFFFFFFFFULL));
    }
    void set_rights(CapRights r) {
        flags_ = (flags_ & 0x00000000FFFFFFFFULL) | (static_cast<std::uint64_t>(r.raw()) << 32);
    }

    bool is_null_node() const { return type() == CapType::Null; }
    bool is_cdt_root() const { return type() == CapType::CdtRoot; }
    bool is_ram_root() const { return type() == CapType::RamRoot; }
    bool is_pt_table_shadow() const { return type() == CapType::PtTableShadow; }
    bool is_pt_frame_shadow() const { return type() == CapType::PtFrameShadow; }
    bool is_io_pt_shadow() const { return type() == CapType::IoPtShadow; }
    bool is_shadow_node() const {
        return is_pt_table_shadow() || is_pt_frame_shadow() || is_io_pt_shadow();
    }
    // 64B の CapSlot レイアウトを持たない CDT 専用ノードかを判定する
    // （Bound* 7 種は CapSlotOf<Bound*Data> 上に配置され release_cap_slot_node() で解放されるため対象外:
    //   BoundThreadVSpace, BoundThreadFaultEp, BoundThreadOwnSched, BoundSchedCallee,
    //   BoundIrqSched, BoundIommuGroupIoas, BoundDeviceIrq）
    bool is_internal_cdt_node() const {
        switch (type()) {
            case CapType::PtTableShadow:
            case CapType::RamRoot:
            case CapType::IoPtShadow:
            case CapType::PtFrameShadow:
            case CapType::CdtRoot:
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
            case CapType::BoundIommuGroupIoas:
            case CapType::BoundDeviceIrq:
            case CapType::BoundIrqSched:
                return false;
        }
        return false;
    }
};
static_assert(sizeof(CdtHeader) == 8 && alignof(CdtHeader) == 8 && __is_standard_layout(CdtHeader));

struct alignas(8) CdtRoot {
    CdtHeader header_{static_cast<std::uint64_t>(CapType::CdtRoot)}; // offset 0 (8B)
    CdtLink*  child_{nullptr};                                       // offset 8 (8B)

    constexpr CdtRoot() = default;
    CdtRoot(const CdtRoot&) = delete;
    CdtRoot& operator=(const CdtRoot&) = delete;
    CdtRoot(CdtRoot&&) = delete;
    CdtRoot& operator=(CdtRoot&&) = delete;
    ~CdtRoot() = default;

    CdtHeader* cdt_header() { return &header_; }
    const CdtHeader* cdt_header() const { return &header_; }

    CdtLink* first_child() const { return child_; }
    void set_first_child(CdtLink* c) { child_ = c; }

    [[nodiscard]] CdtNode create_child_node(std::uint64_t flags);
    [[nodiscard]] CdtNode create_child_node(CapType node_type, std::uint16_t aux_val = 0);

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
    CdtHeader  header_{};              // offset 0  (8B)
    CdtHeader* parent_{nullptr};       // offset 8  (8B): CdtRoot または CdtNode の先頭
    CdtLink*   next_sibling_{nullptr}; // offset 16 (8B)

    CdtLink() = default;
    CdtLink(const CdtLink&) = delete;
    CdtLink& operator=(const CdtLink&) = delete;
    CdtLink(CdtLink&& other) noexcept { move_link_from(other); }
    CdtLink& operator=(CdtLink&& other) noexcept {
        if (this == &other) return *this;
        if (!is_null_node() || parent_ != nullptr) {
            kernel_panic("CdtLink::operator=: target is not null/unlinked");
        }
        move_link_from(other);
        return *this;
    }
    ~CdtLink() {
        if (!is_null_node() || parent_ != nullptr) {
            kernel_panic("~CdtLink: destroyed while non-null or linked");
        }
    }

    std::uint64_t flags() const { return header_.flags(); }
    void set_flags(std::uint64_t f) { header_.set_flags(f); }

    CdtHeader* parent() const { return parent_; }
    void set_parent(CdtHeader* p) { parent_ = p; }
    CdtLink* next_sibling() const { return next_sibling_; }
    void set_next_sibling(CdtLink* s) { next_sibling_ = s; }

    CapType type() const { return header_.type(); }
    void set_type(CapType t) { header_.set_type(t); }
    std::uint16_t aux() const { return header_.aux(); }
    std::size_t pt_shadow_index() const { return header_.pt_shadow_index(); }
    CapRights rights() const { return header_.rights(); }
    void set_rights(CapRights r) { header_.set_rights(r); }

    bool is_null_node() const { return header_.is_null_node(); }
    bool is_cdt_root() const { return header_.is_cdt_root(); }
    bool is_ram_root() const { return header_.is_ram_root(); }
    bool is_pt_table_shadow() const { return header_.is_pt_table_shadow(); }
    bool is_pt_frame_shadow() const { return header_.is_pt_frame_shadow(); }
    bool is_io_pt_shadow() const { return header_.is_io_pt_shadow(); }
    bool is_shadow_node() const { return header_.is_shadow_node(); }
    bool is_internal_cdt_node() const { return header_.is_internal_cdt_node(); }

private:
    friend struct CdtRoot;
    friend struct CdtNode;
    template <typename T>
        requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
    friend struct CdtLeaf;
    friend struct detail::CdtAccess;

    void clear_fields() noexcept {
        header_.flags_ = 0;
        parent_ = nullptr;
        next_sibling_ = nullptr;
    }

    void init_internal_link(CapType node_type, std::uint16_t aux_val = 0) noexcept {
        parent_ = nullptr;
        next_sibling_ = nullptr;
        header_.flags_ = static_cast<std::uint64_t>(node_type)
                       | (static_cast<std::uint64_t>(aux_val) << 16);
    }

    void move_link_from(CdtLink& other) noexcept;
};
static_assert(sizeof(CdtLink) == 24 && alignof(CdtLink) == 8 && __is_standard_layout(CdtLink));
static_assert(__builtin_offsetof(CdtLink, header_) == 0);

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
        if (!is_null_node() || parent() != nullptr) {
            reset();
        }
        if (!other.is_null_node() || other.parent() != nullptr) {
            data_ = other.take_data();
            link_ = std::move(other.link_);
        }
        return *this;
    }
    ~CdtLeaf() {
        if (!is_null_node() || parent() != nullptr) {
            reset();
        }
    }

    CdtLink* cdt_link() { return &link_; }
    const CdtLink* cdt_link() const { return &link_; }

    CdtHeader* parent() const { return link_.parent(); }
    CdtLink* next_sibling() const { return link_.next_sibling(); }
    CapType type() const { return link_.type(); }
    std::uint16_t aux() const { return link_.aux(); }
    std::size_t pt_shadow_index() const { return link_.pt_shadow_index(); }

    bool is_pt_table_shadow() const { return link_.is_pt_table_shadow(); }
    bool is_pt_frame_shadow() const { return link_.is_pt_frame_shadow(); }
    bool is_io_pt_shadow() const { return link_.is_io_pt_shadow(); }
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
        if (!is_null_node() || parent() != nullptr) {
            reset();
        }
    }

    CdtHeader* cdt_header() { return &link_.header_; }
    const CdtHeader* cdt_header() const { return &link_.header_; }
    CdtLink* cdt_link() { return &link_; }
    const CdtLink* cdt_link() const { return &link_; }

    CdtHeader* parent() const { return link_.parent(); }
    void set_parent(CdtHeader* p) { link_.set_parent(p); }
    CdtLink* next_sibling() const { return link_.next_sibling(); }
    void set_next_sibling(CdtLink* s) { link_.set_next_sibling(s); }
    CdtLink* first_child() const { return child_; }
    void set_first_child(CdtLink* c) { child_ = c; }

    std::uint64_t flags() const { return link_.flags(); }
    void set_flags(std::uint64_t f) { link_.set_flags(f); }
    CapType type() const { return link_.type(); }

    bool is_ram_root() const { return link_.is_ram_root(); }
    bool is_internal_cdt_node() const { return link_.is_internal_cdt_node(); }
    bool is_null_node() const { return link_.is_null_node(); }

    [[nodiscard]] static CdtNode create_rootless(std::uint64_t flags);
    [[nodiscard]] static CdtNode create_rootless(CapType node_type, std::uint16_t aux_val = 0);

    [[nodiscard]] CdtNode create_child_node(std::uint64_t flags);
    [[nodiscard]] CdtNode create_child_node(CapType node_type, std::uint16_t aux_val = 0);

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
    const CdtHeader* cur = parent();
    while (cur != nullptr) {
        if (cur == anc_hdr) return true;
        if (cur->is_cdt_root()) return false;
        cur = reinterpret_cast<const CdtNode*>(cur)->parent();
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
    template <typename S>
        requires (!std::is_same_v<S, CdtRoot> && !std::is_same_v<S, CdtNode> &&
                  requires(S* s) { s->cdt_node(); } &&
                  std::is_same_v<decltype(std::declval<S*>()->cdt_node()), CdtNode*>)
    CdtParentPtr(S* s) : header(s ? s->cdt_node()->cdt_header() : nullptr) {}

    explicit constexpr operator bool() const { return header != nullptr; }

    [[nodiscard]] CdtNode create_child_node(std::uint64_t flags) const;
    [[nodiscard]] CdtNode create_child_node(CapType node_type, std::uint16_t aux_val = 0) const;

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

} // namespace oz
