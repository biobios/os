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
#ifndef OZ_TESTING_KERNEL_CNODE
class SchedNode;
#endif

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
#ifndef OZ_TESTING_KERNEL_CNODE
template <> struct RefTraits<SchedNode>         { static void add_ref(SchedNode* ptr);         static void release(SchedNode* ptr); };
#endif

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

static_assert(sizeof(RefPtr<RamObject>) == 8 &&
              alignof(RefPtr<RamObject>) == 8 &&
              __is_standard_layout(RefPtr<RamObject>),
              "RefPtr<T> must be 8 bytes, 8B aligned, and standard-layout");

} // namespace oz
