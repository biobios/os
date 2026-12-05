#pragma once

#include <cstdint>
#include <cstddef>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <concepts>

#include <bits/integer_sequence.hpp>
#include <bits/fundamental_traits.hpp>

#include <oz/SyscallNumbers.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/Cptr.hpp>

#include "core/syscall/SyscallCommon.hpp"
#include "core/syscall/SyscallDispatch.hpp"
#include "core/CNode.hpp"
#include "core/ExecutionContext.hpp"

namespace oz {

// ===========================================================================
// Invocation Register Arguments (x86-64 ABI)
// ===========================================================================

struct InvocationArgs {
    std::uint64_t raw_rax{0};
    std::uint64_t raw_rsi{0};
    std::uint64_t receiver_cptr{0}; // rdi
    std::uint32_t op{0};            // rsi[15:0]
    std::uint32_t flags{0};         // unshifted flags (rsi & ~0xFFFFULL)
    IpcSendCapMode send_cap_mode{IpcSendCapMode::NONE};
    std::uint64_t send_cptr{0};     // r12 (when send_cap_mode != NONE)
    std::uint64_t recv_cptr{0};     // r13
    std::uint64_t payload[5]{0, 0, 0, 0, 0}; // rdx, r10, r8, r9, r12 (0 when send_cap_mode != NONE)
};

inline InvocationArgs make_invocation_args(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t r12, std::uint64_t r13, std::uint64_t raw_rax) {
    InvocationArgs args{};
    args.raw_rax = raw_rax;
    args.raw_rsi = rsi;
    args.receiver_cptr = rdi;
    args.op = static_cast<std::uint32_t>(rsi & 0xFFFFULL);
    args.flags = static_cast<std::uint32_t>(rsi & ~0xFFFFULL);
    args.send_cap_mode = get_ipc_cap_mode(raw_rax);
    args.send_cptr = (args.send_cap_mode != IpcSendCapMode::NONE) ? r12 : CPTR_NULL;
    args.recv_cptr = r13;
    args.payload[0] = rdx;
    args.payload[1] = r10;
    args.payload[2] = r8;
    args.payload[3] = r9;
    args.payload[4] = (args.send_cap_mode == IpcSendCapMode::NONE) ? r12 : 0ULL;
    return args;
}

// ===========================================================================
// Invocation Argument Extractors
// ===========================================================================

template <typename T>
struct InvocationArgExtractor {
    static ArgExtractResult<T> extract(ExecutionContext* /*ctx*/, std::uint64_t raw) {
        return SyscallArgExtractor<T>::extract(raw);
    }
};

// 1. SlotRef
template <CapRights SlotRights, CapRights ParentRights>
struct InvocationArgExtractor<SlotRef<SlotRights, ParentRights>> {
    static ArgExtractResult<SlotRef<SlotRights, ParentRights>> extract(ExecutionContext* ctx, std::uint64_t raw) {
        return SyscallArgExtractor<SlotRef<SlotRights, ParentRights>>::extract(ctx, raw);
    }
};

// 2. CapRef<T, Rights>
template <KernelObjectCap T, CapRights Rights>
struct InvocationArgExtractor<CapRef<T, Rights>> {
    static ArgExtractResult<CapRef<T, Rights>> extract(ExecutionContext* ctx, std::uint64_t raw) {
        ResolvedSlot res = resolve_cslot(ctx, raw);
        if (res.error != 0) {
            return ArgExtractResult<CapRef<T, Rights>>::failure(res.error);
        }
        if (!res.slot || res.slot->is_null()) {
            return ArgExtractResult<CapRef<T, Rights>>::failure(SYS_ERR_INVALID);
        }
        if (res.slot->type() != CapTraits<T>::type) {
            // VSpace and PageTable compatibility
            if (!(res.slot->type() == CapType::VSpace && CapTraits<T>::type == CapType::PageTable)) {
                return ArgExtractResult<CapRef<T, Rights>>::failure(SYS_ERR_INVALID_TYPE);
            }
        }
        if (!res.slot->has_rights(Rights)) {
            return ArgExtractResult<CapRef<T, Rights>>::failure(SYS_ERR_PERM);
        }
        auto* obj = reinterpret_cast<T*>(res.slot->object());
        return ArgExtractResult<CapRef<T, Rights>>::success(CapRef<T, Rights>{obj});
    }
};

// 3. Kernel Object Pointers (T* requires WRITE, const T* requires READ)
template <KernelObjectCap T>
struct InvocationArgExtractor<T*> {
    static ArgExtractResult<T*> extract(ExecutionContext* ctx, std::uint64_t raw) {
        auto res = InvocationArgExtractor<CapRef<T, CapRights::WRITE>>::extract(ctx, raw);
        if (!res.ok()) return ArgExtractResult<T*>::failure(res.error);
        return ArgExtractResult<T*>::success(res.value->get());
    }
};

template <KernelObjectCap T>
struct InvocationArgExtractor<const T*> {
    static ArgExtractResult<const T*> extract(ExecutionContext* ctx, std::uint64_t raw) {
        auto res = InvocationArgExtractor<CapRef<T, CapRights::READ>>::extract(ctx, raw);
        if (!res.ok()) return ArgExtractResult<const T*>::failure(res.error);
        return ArgExtractResult<const T*>::success(res.value->get());
    }
};

// 4. ExecutionContext* / Thread*
template <>
struct InvocationArgExtractor<ExecutionContext*> {
    static ArgExtractResult<ExecutionContext*> extract(ExecutionContext* ctx, std::uint64_t raw) {
        ResolvedSlot res = resolve_cslot(ctx, raw);
        if (res.error != 0) return ArgExtractResult<ExecutionContext*>::failure(res.error);
        if (!res.slot || res.slot->type() != CapType::TCB || !res.slot->has_rights(CapRights::WRITE)) {
            return ArgExtractResult<ExecutionContext*>::failure(SYS_ERR_PERM);
        }
        auto tcb_cap = TypedCap<TcbData>::from(res.slot);
        if (!tcb_cap || !tcb_cap->tcb || !tcb_cap->tcb->getThread()) {
            return ArgExtractResult<ExecutionContext*>::failure(SYS_ERR_INVALID_TYPE);
        }
        return ArgExtractResult<ExecutionContext*>::success(static_cast<ExecutionContext*>(tcb_cap->tcb->getThread()));
    }
};

template <>
struct InvocationArgExtractor<Thread*> {
    static ArgExtractResult<Thread*> extract(ExecutionContext* ctx, std::uint64_t raw) {
        auto res = InvocationArgExtractor<ExecutionContext*>::extract(ctx, raw);
        if (!res.ok()) return ArgExtractResult<Thread*>::failure(res.error);
        return ArgExtractResult<Thread*>::success(static_cast<Thread*>(*res.value));
    }
};

// ===========================================================================
// Type-safe Dispatch Templates
// ===========================================================================

template <typename Target, typename Stored>
inline bool extract_invocation_arg(ExecutionContext* ctx, std::uint64_t raw, Stored& out, int& error) {
    auto res = InvocationArgExtractor<Target>::extract(ctx, raw);
    if (!res.ok()) {
        error = (res.error != 0) ? res.error : static_cast<int>(SYS_ERR_INVALID);
        return false;
    }
    out = std::move(*res.value);
    return true;
}

// Case 1: func(Receiver, Args...)
template <typename Ret, typename Receiver, typename... Args, std::size_t... Is>
inline IpcPayload dispatch_invocation_impl(
    Ret (*func)(Receiver, Args...),
    Receiver receiver,
    ExecutionContext* ctx,
    const InvocationArgs& inv_args,
    index_sequence<Is...>
) {
    static_assert(sizeof...(Args) <= 4, "Invocation supports at most 4 payload arguments");
    std::tuple<std::decay_t<Args>...> args;
    int error = 0;

    bool ok = (extract_invocation_arg<Args>(ctx, inv_args.payload[Is], std::get<Is>(args), error) && ...);

    if (!ok) {
        return IpcPayload(error != 0 ? error : static_cast<int>(SYS_ERR_INVALID));
    }

    if constexpr (std::is_void_v<Ret>) {
        std::apply(func, std::tuple_cat(std::make_tuple(receiver), std::move(args)));
        return IpcPayload(0);
    } else {
        return std::apply(func, std::tuple_cat(std::make_tuple(receiver), std::move(args)));
    }
}

template <typename Ret, typename Receiver, typename... Args>
    requires (sizeof...(Args) <= 4)
inline IpcPayload dispatch_invocation(
    Ret (*func)(Receiver, Args...),
    Receiver receiver,
    ExecutionContext* ctx,
    const InvocationArgs& inv_args
) {
    return dispatch_invocation_impl(func, receiver, ctx, inv_args, index_sequence_for<Args...>{});
}

// Case 2: func(ExecutionContext*, Receiver, Args...)
template <typename Ret, typename Receiver, typename... Args, std::size_t... Is>
inline IpcPayload dispatch_invocation_ctx_impl(
    Ret (*func)(ExecutionContext*, Receiver, Args...),
    Receiver receiver,
    ExecutionContext* ctx,
    const InvocationArgs& inv_args,
    index_sequence<Is...>
) {
    static_assert(sizeof...(Args) <= 4, "Invocation supports at most 4 payload arguments");
    std::tuple<std::decay_t<Args>...> args;
    int error = 0;

    bool ok = (extract_invocation_arg<Args>(ctx, inv_args.payload[Is], std::get<Is>(args), error) && ...);

    if (!ok) {
        return IpcPayload(error != 0 ? error : static_cast<int>(SYS_ERR_INVALID));
    }

    if constexpr (std::is_void_v<Ret>) {
        std::apply(func, std::tuple_cat(std::make_tuple(ctx, receiver), std::move(args)));
        return IpcPayload(0);
    } else {
        return std::apply(func, std::tuple_cat(std::make_tuple(ctx, receiver), std::move(args)));
    }
}

template <typename Ret, typename Receiver, typename... Args>
    requires (sizeof...(Args) <= 4)
inline IpcPayload dispatch_invocation(
    Ret (*func)(ExecutionContext*, Receiver, Args...),
    Receiver receiver,
    ExecutionContext* ctx,
    const InvocationArgs& inv_args
) {
    return dispatch_invocation_ctx_impl(func, receiver, ctx, inv_args, index_sequence_for<Args...>{});
}

} // namespace oz
