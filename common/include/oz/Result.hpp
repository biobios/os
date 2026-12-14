#pragma once

#include <cstdint>
#include <cstddef>
#include <utility>
#include <new>

namespace oz {

enum class OzError : std::int32_t {
    Success = 0,
    InvalidArgument,
    OutOfMemory,
    OutOfSlots,
    NotFound,
    PermissionDenied,
    AlreadyExists,
    BufferTooSmall,
    ChannelClosed,
    Timeout,
    InvalidCptr,
    Deadlock,
    WouldBlock,
    NotSupported,
    SystemError,
};

// ReplyRecv Phase 2 error offset contract
constexpr int SYS_ERR_RECV_PHASE_OFFSET = -100;

inline constexpr int make_recv_phase_error(int err) noexcept {
    return (err < 0) ? (err + SYS_ERR_RECV_PHASE_OFFSET) : err;
}

inline constexpr bool is_reply_completed_error(std::int64_t code) noexcept {
    return code < SYS_ERR_RECV_PHASE_OFFSET;
}

inline constexpr int unwrap_recv_phase_error(std::int64_t code) noexcept {
    return is_reply_completed_error(code)
        ? static_cast<int>(code - SYS_ERR_RECV_PHASE_OFFSET)
        : static_cast<int>(code);
}

// カーネル負数エラーコード (SYS_ERR_*) から OzError への統一マッピングヘルパー
inline constexpr OzError to_oz_error(std::int64_t sys_ret) noexcept {
    if (sys_ret >= 0) return OzError::Success;
    switch (unwrap_recv_phase_error(sys_ret)) {
        case -1:  return OzError::InvalidArgument;   // SYS_ERR_INVALID
        case -2:  return OzError::WouldBlock;        // SYS_ERR_WOULDBLOCK
        case -3:  return OzError::ChannelClosed;     // SYS_ERR_CANCELLED
        case -4:  return OzError::Deadlock;          // SYS_ERR_DEADLK
        case -5:  return OzError::InvalidArgument;   // SYS_ERR_INVALID_TYPE
        case -6:  return OzError::AlreadyExists;     // SYS_ERR_BUSY / SYS_ERR_SLOT_OCCUPIED
        case -7:  return OzError::InvalidArgument;   // SYS_ERR_INVALID_STATE
        case -8:  return OzError::PermissionDenied;  // SYS_ERR_PERM
        case -9:  return OzError::OutOfMemory;       // SYS_ERR_NO_MEMORY
        case -10: return OzError::InvalidCptr;       // SYS_ERR_INVALID_CPTR
        case -11: return OzError::InvalidCptr;       // SYS_ERR_LOOKUP_GUARD_MISMATCH
        case -12: return OzError::InvalidCptr;       // SYS_ERR_LOOKUP_NOT_CNODE
        case -13: return OzError::OutOfSlots;        // SYS_ERR_NO_SLOTS
        case -14: return OzError::NotSupported;      // SYS_ERR_NOT_SUPPORTED
        default:  return OzError::SystemError;
    }
}

namespace detail {
template <typename T>
concept DefaultConstructible = requires { T(); };

template <typename T>
concept ArithmeticLike = requires(T a) {
    +a;
    -a;
    a + a;
    a == 0;
};
} // namespace detail

template <typename T, typename E = OzError>
class Result {
private:
    union {
        T value_;
        E error_;
    };
    bool is_ok_{true};

    void destroy_active() {
        if (is_ok_) {
            value_.~T();
        } else {
            error_.~E();
        }
    }

public:
    constexpr Result() requires detail::DefaultConstructible<T>
        : value_{}, is_ok_(true) {}

    constexpr Result(const T& val) : value_(val), is_ok_(true) {}
    constexpr Result(T&& val) : value_(std::move(val)), is_ok_(true) {}
    constexpr Result(E err) : error_(err), is_ok_(false) {}

    ~Result() {
        destroy_active();
    }

    Result(const Result& other) : is_ok_(other.is_ok_) {
        if (is_ok_) {
            new (&value_) T(other.value_);
        } else {
            new (&error_) E(other.error_);
        }
    }

    Result(Result&& other) noexcept : is_ok_(other.is_ok_) {
        if (is_ok_) {
            new (&value_) T(std::move(other.value_));
        } else {
            new (&error_) E(std::move(other.error_));
        }
    }

    Result& operator=(const Result& other) {
        if (this != &other) {
            destroy_active();
            is_ok_ = other.is_ok_;
            if (is_ok_) {
                new (&value_) T(other.value_);
            } else {
                new (&error_) E(other.error_);
            }
        }
        return *this;
    }

    Result& operator=(Result&& other) noexcept {
        if (this != &other) {
            destroy_active();
            is_ok_ = other.is_ok_;
            if (is_ok_) {
                new (&value_) T(std::move(other.value_));
            } else {
                new (&error_) E(std::move(other.error_));
            }
        }
        return *this;
    }

    constexpr bool is_ok() const noexcept { return is_ok_; }
    constexpr bool is_err() const noexcept { return !is_ok_; }
    constexpr explicit operator bool() const noexcept { return is_ok_; }

    constexpr const T& value() const & { return value_; }
    constexpr T& value() & { return value_; }
    constexpr T&& value() && { return std::move(value_); }

    constexpr T value_or(T fallback) const & {
        return is_ok_ ? value_ : fallback;
    }
    constexpr T value_or(T fallback) && {
        return is_ok_ ? std::move(value_) : fallback;
    }

    constexpr E error() const noexcept { return error_; }

    template <typename F>
    constexpr auto and_then(F&& f) & {
        if (is_ok_) {
            return f(value_);
        } else {
            using ReturnType = decltype(f(value_));
            return ReturnType(error_);
        }
    }

    template <typename F>
    constexpr auto and_then(F&& f) const & {
        if (is_ok_) {
            return f(value_);
        } else {
            using ReturnType = decltype(f(value_));
            return ReturnType(error_);
        }
    }

    template <typename F>
    constexpr auto and_then(F&& f) && {
        if (is_ok_) {
            return f(std::move(value_));
        } else {
            using ReturnType = decltype(f(std::move(value_)));
            return ReturnType(error_);
        }
    }

    template <typename F>
    constexpr auto or_else(F&& f) const & {
        if (!is_ok_) {
            return f(error_);
        } else {
            return *this;
        }
    }

    template <typename F>
    constexpr auto map(F&& f) & {
        using ReturnVal = decltype(f(value_));
        if (is_ok_) {
            return Result<ReturnVal, E>(f(value_));
        } else {
            return Result<ReturnVal, E>(error_);
        }
    }

    template <typename F>
    constexpr auto map(F&& f) const & {
        using ReturnVal = decltype(f(value_));
        if (is_ok_) {
            return Result<ReturnVal, E>(f(value_));
        } else {
            return Result<ReturnVal, E>(error_);
        }
    }

    template <typename F>
    constexpr auto map(F&& f) && {
        using ReturnVal = decltype(f(std::move(value_)));
        if (is_ok_) {
            return Result<ReturnVal, E>(f(std::move(value_)));
        } else {
            return Result<ReturnVal, E>(error_);
        }
    }
};

// Result<void, E> 特殊化
template <typename E>
class Result<void, E> {
private:
    E error_{};
    bool is_ok_{true};

public:
    constexpr Result() : error_{}, is_ok_(true) {}
    constexpr Result(E err) : error_(err), is_ok_(err == E::Success) {}

    constexpr bool is_ok() const noexcept { return is_ok_; }
    constexpr bool is_err() const noexcept { return !is_ok_; }
    constexpr explicit operator bool() const noexcept { return is_ok_; }

    constexpr void value() const {}
    constexpr E error() const noexcept { return error_; }

    template <typename F>
    constexpr auto and_then(F&& f) const {
        if (is_ok_) {
            return f();
        } else {
            using ReturnType = decltype(f());
            return ReturnType(error_);
        }
    }

    template <typename F>
    constexpr auto or_else(F&& f) const {
        if (!is_ok_) {
            return f(error_);
        } else {
            return *this;
        }
    }
};

} // namespace oz
