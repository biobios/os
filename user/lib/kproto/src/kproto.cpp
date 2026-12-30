#include <oz/kproto/kproto.hpp>

namespace oz::kproto::cnode {

Result<void> write(sys::CPtr cnode, const char* buf, std::size_t len) noexcept {
    if (!buf || len == 0) {
        return detail::invoke_void(cnode, static_cast<std::uint32_t>(CNodeOp::Write), 0);
    }
    std::size_t offset = 0;
    while (offset < len) {
        const std::size_t chunk = (len - offset > 32) ? 32 : (len - offset);
        std::uint64_t w[4]{0, 0, 0, 0};
        for (std::size_t i = 0; i < chunk; ++i) {
            const auto byte = static_cast<std::uint64_t>(static_cast<std::uint8_t>(buf[offset + i]));
            w[i / 8] |= (byte << ((i % 8) * 8));
        }
        auto res = detail::invoke_void(cnode,
                                       static_cast<std::uint32_t>(CNodeOp::Write),
                                       static_cast<std::uint64_t>(chunk),
                                       w[0],
                                       w[1],
                                       w[2],
                                       w[3]);
        if (!res.is_ok()) {
            return res.error();
        }
        offset += chunk;
    }
    return {};
}

} // namespace oz::kproto::cnode
