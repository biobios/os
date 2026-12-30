#include "syscall.hpp"
#include "detail/invoke_helpers.hpp"
#include "handle/sched_handle.hpp"

namespace oz {

extern "C" {

void sys_exit(int status) {
    sys_notification_signal(
        CAP_EXIT_NOTIF,
        EXIT_NOTIF_EXITED_BIT | static_cast<std::uint64_t>(static_cast<std::uint32_t>(status))
    );
    sys_park();
}

void sys_park(std::uint32_t tcb_cap) {
    while (true) {
        sys_tcb_bind_sched_node(tcb_cap, 0);
        __asm__ volatile("pause");
    }
}

int sys_tcb_set_cspace(std::uint32_t tcb_cap, std::uint32_t cspace_cap, std::uint32_t rights_mask) {
    if (cspace_cap == INVALID_CAP_ID) return SYS_ERR_INVALID_CPTR;
    std::uint64_t cs = (cspace_cap == 0 || cspace_cap == CAP_SELF_CSPACE)
                         ? detail::root_slot_cptr(CAP_SELF_CSPACE)
                         : detail::root_slot_cptr(cspace_cap);
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap))
                                .set_cspace(cs, rights_mask));
}

int sys_tcb_set_vspace(std::uint32_t tcb_cap, std::uint32_t vspace_cap) {
    if (vspace_cap == INVALID_CAP_ID) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap))
                                .set_vspace(detail::root_slot_cptr(vspace_cap)));
}

int sys_tcb_set_context(std::uint32_t tcb_cap, std::uint64_t rip, std::uint64_t user_rsp) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap))
                                .set_context(rip, user_rsp));
}

int sys_tcb_configure(std::uint32_t tcb_cap, std::uint32_t cspace_cap,
                      std::uint32_t vspace_cap, std::uint64_t rip,
                      std::uint64_t user_rsp) {
    int err = sys_tcb_set_cspace(tcb_cap, cspace_cap);
    if (err != 0) return err;
    err = sys_tcb_set_vspace(tcb_cap, vspace_cap);
    if (err != 0) return err;
    return sys_tcb_set_context(tcb_cap, rip, user_rsp);
}

int sys_tcb_set_fault_endpoint(std::uint32_t tcb_cap, std::uint32_t ep_cap, std::uint32_t exception_mask) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap))
                                .set_fault_ep(detail::optional_slot_cptr(ep_cap), exception_mask));
}

int sys_tcb_set_fault_notification(std::uint32_t tcb_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap))
                                .set_fault_notification(detail::optional_slot_cptr(notif_cap), mask_lo, mask_hi));
}

int sys_tcb_resume_fault(std::uint32_t tcb_cap) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap)).resume_fault());
}

int sys_tcb_get_fault_info(std::uint32_t tcb_cap, TcbFaultInfo* out_info) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap)).get_fault_info(out_info));
}

int sys_tcb_cancel_ipc(std::uint32_t tcb_cap) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap)).cancel_ipc());
}

int sys_tcb_get_cpu_time(std::uint32_t tcb_cap, std::uint64_t* out_cycles) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap)).get_cpu_time(out_cycles));
}

int sys_tcb_get_id(std::uint32_t tcb_cap, std::uint64_t* out_id) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap)).get_id(out_id));
}

int sys_tcb_bind_sched_node(std::uint32_t tcb_cap, std::uint32_t sched_cap) {
    return static_cast<int>(TCBHandle::borrow(detail::root_slot_cptr(tcb_cap))
                                .bind_sched_node(detail::optional_slot_cptr(sched_cap)));
}

int sys_sched_node_bind_notification(std::uint32_t sched_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(SchedNodeHandle::borrow(detail::root_slot_cptr(sched_cap))
                                .bind_notification(detail::optional_slot_cptr(notif_cap), mask_lo, mask_hi));
}

int sys_sched_node_get_state(std::uint32_t sched_cap, SchedNodeStateInfo* out_info) {
    return static_cast<int>(SchedNodeHandle::borrow(detail::root_slot_cptr(sched_cap)).get_state(out_info));
}

std::int64_t sys_sched_node_switch(std::uint32_t caller_sched_cap, std::uint32_t callee_sched_cap, std::uint64_t time_limit_us) {
    return SchedNodeHandle::borrow(detail::root_slot_cptr(caller_sched_cap))
        .switch_to(detail::root_slot_cptr(callee_sched_cap), time_limit_us);
}

} // extern "C"

} // namespace oz
