#pragma once

namespace oz::x86_64 {
class FrameManager;
} // namespace oz::x86_64

namespace oz {

void remap_kernel_wx(x86_64::FrameManager& fm);

} // namespace oz
