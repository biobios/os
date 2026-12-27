#pragma once

#include "core/cap/Cdt.hpp"
#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace oz {

class PageTableObject;
class IOPageTableObject;
class RamObject;
class CNode;
class Endpoint;
class Notification;
class Thread;
struct IommuGroupEntry;
struct PciDeviceEntry;
class SchedNode;

// 侵入型参照カウント操作トレイト（実体は CapData.cpp に配置し、ヘッダ側は前方宣言で完結）
template <typename T>
struct RefTraits;

template <> struct RefTraits<PageTableObject>   { static void add_ref(PageTableObject* ptr);   static void release(PageTableObject* ptr); };
template <> struct RefTraits<IOPageTableObject> { static void add_ref(IOPageTableObject* ptr); static void release(IOPageTableObject* ptr); };
template <> struct RefTraits<RamObject>         { static void add_ref(RamObject* ptr);         static void release(RamObject* ptr); };
template <> struct RefTraits<CNode>             { static void add_ref(CNode* ptr);             static void release(CNode* ptr); };
template <> struct RefTraits<Endpoint>          { static void add_ref(Endpoint* ptr);          static void release(Endpoint* ptr); };
template <> struct RefTraits<Notification>      { static void add_ref(Notification* ptr);      static void release(Notification* ptr); };
template <> struct RefTraits<Thread>            { static void add_ref(Thread* ptr);            static void release(Thread* ptr); };
template <> struct RefTraits<IommuGroupEntry>   { static void add_ref(IommuGroupEntry* ptr);   static void release(IommuGroupEntry* ptr); };
template <> struct RefTraits<PciDeviceEntry>    { static void add_ref(PciDeviceEntry* ptr);    static void release(PciDeviceEntry* ptr); };
template <> struct RefTraits<SchedNode>         { static void add_ref(SchedNode* ptr);         static void release(SchedNode* ptr); };

// 8 バイト侵入型スマートポインタ（公開 adopt / 生ポインタ構築なし）
template <typename T>
class RefPtr {
private:
    T* ptr_{nullptr};

    explicit constexpr RefPtr(T* raw) noexcept : ptr_(raw) {}

public:
    constexpr RefPtr() noexcept = default;
    constexpr RefPtr(std::nullptr_t) noexcept : ptr_(nullptr) {}

    RefPtr(const RefPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_) {
            RefTraits<T>::add_ref(ptr_);
        }
    }

    RefPtr(RefPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    RefPtr& operator=(const RefPtr& other) noexcept {
        if (this != &other) {
            T* old = ptr_;
            ptr_ = other.ptr_;
            if (ptr_) {
                RefTraits<T>::add_ref(ptr_);
            }
            if (old) {
                RefTraits<T>::release(old);
            }
        }
        return *this;
    }

    RefPtr& operator=(RefPtr&& other) noexcept {
        if (this != &other) {
            T* old = ptr_;
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
            if (old) {
                RefTraits<T>::release(old);
            }
        }
        return *this;
    }

    RefPtr& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    ~RefPtr() {
        reset();
    }

    void reset() noexcept {
        if (ptr_) {
            T* old = ptr_;
            ptr_ = nullptr;
            RefTraits<T>::release(old);
        }
    }

    T* get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    T& operator*() const noexcept { return *ptr_; }
    explicit constexpr operator bool() const noexcept { return ptr_ != nullptr; }

    friend constexpr bool operator==(const RefPtr& a, const RefPtr& b) noexcept {
        return a.ptr_ == b.ptr_;
    }
    friend constexpr bool operator==(const RefPtr& a, std::nullptr_t) noexcept {
        return a.ptr_ == nullptr;
    }
    friend constexpr bool operator==(const RefPtr& a, const T* b) noexcept {
        return a.ptr_ == b;
    }

    // 新規オブジェクト構築用（placement new、初期 ref_count == 1 をそのまま引き取る）
    template <typename U, typename... Args>
        requires std::is_base_of_v<ObjectHeader, U>
    friend RefPtr<U> make_ref_at(void* mem, Args&&... args);

    // 埋め込みメンバ・静的配列エントリからの借用参照発行（add_ref を必ず呼ぶ）
    template <typename U>
    friend RefPtr<U> retain_embedded(U* ptr) noexcept;

    // 自己ピン留め用（例: RamObject::reset()）
    template <typename U>
        requires std::is_base_of_v<ObjectHeader, U>
    friend RefPtr<U> ref_from_this(U* self) noexcept;

    // 非ロック時・破棄競合を許容する自己ピン留め（ref_count == 0 なら null を返す）
    template <typename U>
        requires std::is_base_of_v<ObjectHeader, U>
    friend RefPtr<U> try_ref_from_this(U* self) noexcept;
};

template <typename U, typename... Args>
    requires std::is_base_of_v<ObjectHeader, U>
inline RefPtr<U> make_ref_at(void* mem, Args&&... args) {
    if (!mem) {
        return {};
    }
    return RefPtr<U>(std::construct_at(reinterpret_cast<U*>(mem), std::forward<Args>(args)...));
}

template <typename U>
inline RefPtr<U> retain_embedded(U* ptr) noexcept {
    if (!ptr) {
        return {};
    }
    RefTraits<U>::add_ref(ptr);
    return RefPtr<U>(ptr);
}

template <typename U>
    requires std::is_base_of_v<ObjectHeader, U>
inline RefPtr<U> ref_from_this(U* self) noexcept {
    if (!self) {
        return {};
    }
    RefTraits<U>::add_ref(self);
    return RefPtr<U>(self);
}

template <typename U>
    requires std::is_base_of_v<ObjectHeader, U>
inline RefPtr<U> try_ref_from_this(U* self) noexcept {
    if (!self || !self->try_add_ref()) {
        return {};
    }
    return RefPtr<U>(self);
}

static_assert(sizeof(RefPtr<RamObject>) == 8 &&
              alignof(RefPtr<RamObject>) == 8 &&
              __is_standard_layout(RefPtr<RamObject>),
              "RefPtr<T> must be 8 bytes, 8B aligned, and standard-layout");

// Tagged 8-byte RAII owner handle for L1 PageTableObject / IOPageTableObject FrameShadow.
//   tagged_ == 0               -> ownerless (boot/firmware frame)
//   (tagged_ & 1) == 0 && != 0 -> RefPtr<RamObject>
//   (tagged_ & 1) == 1         -> RefPtr<PciDeviceEntry>
class alignas(8) FrameOwnerRef {
private:
    static constexpr std::uintptr_t TAG_DEVICE = 1u;
    static constexpr std::uintptr_t PTR_MASK   = ~std::uintptr_t{1u};

    std::uintptr_t tagged_{0};

    void add_ref_current() noexcept {
        if (tagged_ == 0) return;
        if ((tagged_ & TAG_DEVICE) != 0) {
            RefTraits<PciDeviceEntry>::add_ref(reinterpret_cast<PciDeviceEntry*>(tagged_ & PTR_MASK));
        } else {
            RefTraits<RamObject>::add_ref(reinterpret_cast<RamObject*>(tagged_));
        }
    }

    static void release_raw(std::uintptr_t raw) noexcept {
        if (raw == 0) return;
        if ((raw & TAG_DEVICE) != 0) {
            RefTraits<PciDeviceEntry>::release(reinterpret_cast<PciDeviceEntry*>(raw & PTR_MASK));
        } else {
            RefTraits<RamObject>::release(reinterpret_cast<RamObject*>(raw));
        }
    }

public:
    constexpr FrameOwnerRef() noexcept = default;
    constexpr FrameOwnerRef(std::nullptr_t) noexcept : tagged_(0) {}

    explicit FrameOwnerRef(const RefPtr<RamObject>& ram) noexcept {
        if (ram) {
            RamObject* p = ram.get();
            RefTraits<RamObject>::add_ref(p);
            const auto addr = reinterpret_cast<std::uintptr_t>(p);
            if ((addr & TAG_DEVICE) != 0) {
                kernel_panic("FrameOwnerRef: unaligned RamObject pointer");
            }
            tagged_ = addr;
        }
    }

    explicit FrameOwnerRef(const RefPtr<PciDeviceEntry>& dev) noexcept {
        if (dev) {
            PciDeviceEntry* p = dev.get();
            RefTraits<PciDeviceEntry>::add_ref(p);
            const auto addr = reinterpret_cast<std::uintptr_t>(p);
            if ((addr & TAG_DEVICE) != 0) {
                kernel_panic("FrameOwnerRef: unaligned PciDeviceEntry pointer");
            }
            tagged_ = addr | TAG_DEVICE;
        }
    }

    FrameOwnerRef(const FrameOwnerRef& other) noexcept : tagged_(other.tagged_) {
        add_ref_current();
    }

    FrameOwnerRef(FrameOwnerRef&& other) noexcept : tagged_(other.tagged_) {
        other.tagged_ = 0;
    }

    FrameOwnerRef& operator=(const FrameOwnerRef& other) noexcept {
        if (this != &other) {
            const std::uintptr_t old = tagged_;
            tagged_ = other.tagged_;
            add_ref_current();
            release_raw(old);
        }
        return *this;
    }

    FrameOwnerRef& operator=(FrameOwnerRef&& other) noexcept {
        if (this != &other) {
            const std::uintptr_t old = tagged_;
            tagged_ = other.tagged_;
            other.tagged_ = 0;
            release_raw(old);
        }
        return *this;
    }

    FrameOwnerRef& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    ~FrameOwnerRef() {
        reset();
    }

    void reset() noexcept {
        if (tagged_ != 0) {
            const std::uintptr_t old = tagged_;
            tagged_ = 0;
            release_raw(old);
        }
    }

    bool is_null() const noexcept { return tagged_ == 0; }
    bool is_ram() const noexcept { return tagged_ != 0 && (tagged_ & TAG_DEVICE) == 0; }
    bool is_device() const noexcept { return (tagged_ & TAG_DEVICE) != 0; }
    explicit constexpr operator bool() const noexcept { return tagged_ != 0; }

    RamObject* ram() const noexcept {
        return is_ram() ? reinterpret_cast<RamObject*>(tagged_) : nullptr;
    }

    PciDeviceEntry* device() const noexcept {
        return is_device() ? reinterpret_cast<PciDeviceEntry*>(tagged_ & PTR_MASK) : nullptr;
    }

    friend constexpr bool operator==(const FrameOwnerRef& a, const FrameOwnerRef& b) noexcept {
        return a.tagged_ == b.tagged_;
    }
    friend constexpr bool operator==(const FrameOwnerRef& a, std::nullptr_t) noexcept {
        return a.tagged_ == 0;
    }
};
static_assert(sizeof(FrameOwnerRef) == 8 &&
              alignof(FrameOwnerRef) == 8 &&
              __is_standard_layout(FrameOwnerRef),
              "FrameOwnerRef must be 8 bytes, 8B aligned, and standard-layout");

} // namespace oz
