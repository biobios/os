#include <oz/rt/root_cspace.hpp>

namespace {

constexpr std::size_t DEFAULT_ROOT_CNODE_WORDS =
    oz::rt::detail::cnode_bitmap_words(oz::rt::RootCSpace::DEFAULT_SIZE_BITS);

alignas(64) std::atomic<std::uint64_t> default_root_cnode_bitmap[DEFAULT_ROOT_CNODE_WORDS]{};

} // namespace

extern "C" __attribute__((weak)) constinit const oz::rt::RootCNodeConfig oz_rt_root_cnode_config{
    default_root_cnode_bitmap,
    DEFAULT_ROOT_CNODE_WORDS,
    oz::rt::RootCSpace::DEFAULT_SIZE_BITS,
};
