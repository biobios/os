#include "core/RamObject.hpp"

namespace oz {

void release_slab_backed_object(KernelObject* obj) {
    if (!obj) return;
    std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(obj);
    auto* slab = reinterpret_cast<ObjectSlab*>(addr & ~0xFFFULL);
    std::size_t idx = (addr - slab->slots_base_addr()) / slab->slot_size();
    obj->~KernelObject();
    slab->free_slot(idx);
}

int ObjectSlab::create_object(ObjectType type, Capability* dest_slot, CapRights parent_rights) {
    if (!dest_slot || !dest_slot->is_null()) return static_cast<int>(SYS_ERR_INVALID);

    CapRights child_rights(parent_rights.slot, parent_rights.comm, CapRights::ALL.object);
    std::size_t idx = 0;
    switch (type) {
        case ObjectType::RecvEndpoint: {
            void* mem = alloc_slot_mem(sizeof(Endpoint), alignof(Endpoint), idx);
            if (!mem) {
                return (sizeof(Endpoint) > slot_size_)
                    ? static_cast<int>(SYS_ERR_INVALID_TYPE)
                    : static_cast<int>(SYS_ERR_NO_MEMORY);
            }
            auto* ep = new (mem) Endpoint(true);
            ep->setSlabBacked(true);
            init_recv_endpoint_slot(dest_slot, ep, child_rights);
            cdt_insert_child(&children_root_, dest_slot);
            return 0;
        }
        case ObjectType::Notification: {
            void* mem = alloc_slot_mem(sizeof(Notification), alignof(Notification), idx);
            if (!mem) {
                return (sizeof(Notification) > slot_size_)
                    ? static_cast<int>(SYS_ERR_INVALID_TYPE)
                    : static_cast<int>(SYS_ERR_NO_MEMORY);
            }
            auto* notif = new (mem) Notification(true);
            notif->setSlabBacked(true);
            init_notification_slot(dest_slot, notif, child_rights);
            cdt_insert_child(&children_root_, dest_slot);
            return 0;
        }
        case ObjectType::Baton: {
            void* mem = alloc_slot_mem(sizeof(Baton), alignof(Baton), idx);
            if (!mem) {
                return (sizeof(Baton) > slot_size_)
                    ? static_cast<int>(SYS_ERR_INVALID_TYPE)
                    : static_cast<int>(SYS_ERR_NO_MEMORY);
            }
            auto* baton = new (mem) Baton(true);
            baton->setSlabBacked(true);
            init_baton_slot(dest_slot, baton, child_rights);
            cdt_insert_child(&children_root_, dest_slot);
            return 0;
        }
        case ObjectType::TCB: {
            void* mem = alloc_slot_mem(TCB_BLOCK_SIZE, TCB_BLOCK_ALIGN, idx);
            if (!mem) {
                return (TCB_BLOCK_SIZE > slot_size_)
                    ? static_cast<int>(SYS_ERR_INVALID_TYPE)
                    : static_cast<int>(SYS_ERR_NO_MEMORY);
            }
            TCB* tcb = detail::construct_tcb_in_block(mem, true);
            init_tcb_slot(dest_slot, tcb, child_rights);
            cdt_insert_child(&children_root_, dest_slot);
            return 0;
        }
        default:
            return static_cast<int>(SYS_ERR_INVALID_TYPE);
    }
}

} // namespace oz
