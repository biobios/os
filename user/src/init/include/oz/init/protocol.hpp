#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/Result.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::init {

namespace init_caps {

inline constexpr const char* READY_EP = "init/ready_ep";

} // namespace init_caps

namespace args {

inline constexpr const char* VMM_SELF_VSPACE = "oz.vmm.self_vspace=";
inline constexpr const char* INITRD_VIEW = "oz.initrd.view=";
inline constexpr const char* INITRD_OFFSET = "oz.initrd.offset=";
inline constexpr const char* INITRD_SIZE = "oz.initrd.size=";
inline constexpr const char* INITRD_FRAME_SIZE = "oz.initrd.frame_size=";

[[nodiscard]] inline bool parse_u64_arg(int argc,
                                        const char* const* argv,
                                        const char* prefix,
                                        std::uint64_t& out) noexcept {
    if (argc <= 0 || !argv || !prefix || prefix[0] == '\0') {
        return false;
    }
    std::size_t plen = 0;
    while (prefix[plen] != '\0') {
        ++plen;
    }
    for (int i = 0; i < argc; ++i) {
        const char* a = argv[i];
        if (!a) {
            continue;
        }
        bool match = true;
        for (std::size_t k = 0; k < plen; ++k) {
            if (a[k] != prefix[k]) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }
        const char* s = a + plen;
        if (s[0] == '\0') {
            return false;
        }
        std::uint64_t base = 10ULL;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            base = 16ULL;
            s += 2;
            if (s[0] == '\0') {
                return false;
            }
        }
        std::uint64_t val = 0;
        for (std::size_t k = 0; s[k] != '\0'; ++k) {
            const char c = s[k];
            std::uint64_t digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<std::uint64_t>(c - '0');
            } else if (base == 16ULL && c >= 'a' && c <= 'f') {
                digit = 10ULL + static_cast<std::uint64_t>(c - 'a');
            } else if (base == 16ULL && c >= 'A' && c <= 'F') {
                digit = 10ULL + static_cast<std::uint64_t>(c - 'A');
            } else {
                return false;
            }
            if (val > (~std::uint64_t{0} - digit) / base) {
                return false;
            }
            val = (val * base) + digit;
        }
        out = val;
        return true;
    }
    return false;
}

} // namespace args

enum class Op : std::uint32_t {
    Ready = 1,
};

struct ReadyReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::Ready)};
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint64_t reserved{0};
};
static_assert(sizeof(ReadyReq) == 16);
static_assert(sizeof(ReadyReq) <= ipc::MAX_CAP_INLINE_BYTES);

struct ReadyResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(ReadyResp) == 8);
static_assert(sizeof(ReadyResp) <= ipc::MAX_INLINE_BYTES);

namespace client {

[[nodiscard]] inline Result<void> signal_ready(sys::CPtr ready_ep,
                                               sys::CPtr published_ep = sys::CPTR_NULL,
                                               OzError status = OzError::Success) noexcept {
    if (ready_ep.is_null()) {
        return OzError::InvalidCptr;
    }
    const ReadyReq req{
        .op = static_cast<std::uint32_t>(Op::Ready),
        .status = static_cast<std::int32_t>(status),
        .reserved = 0,
    };
    const sys::Message msg = published_ep.is_valid()
                                 ? ipc::pack_with_cap(req, published_ep, IpcSendCapMode::COPY)
                                 : ipc::pack(req);
    auto res = ipc::call<ReadyResp>(ready_ep, msg);
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

} // namespace client

} // namespace oz::init
