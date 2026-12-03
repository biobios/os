#include "core/ExecutionContext.hpp"

namespace oz {

ExecutionContext::ExecutionContext(std::uint64_t id, PhysicalAddress<PageTable> pml4_phys)
    : id(id), state(ThreadState::Unconfigured), pml4_phys(pml4_phys) {
}

ExecutionContext::~ExecutionContext() {
    if (!root_cslot.is_null()) {
        cdt_remove_and_reparent(&root_cslot);
    }
}

} // namespace oz
