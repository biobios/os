#pragma once

#include <cstdint>

namespace oz {

enum class Syscall : std::uint64_t {
    None      = 0,
    Call      = 1, // [新 1] 双方向同期 RPC 呼び出し (カーネルオブジェクト操作 & ユーザ空間 IPC)
    ReplyRecv = 2, // [新 2] クライアント返答 ＆ 次要求受信待機 (サーバメインループ)
    Recv      = 3, // [新 3] 単方向メッセージ受信待機 (オープン待機)
    Reply     = 4, // [新 4] クライアント返答のみ (非待機・SchedNode 返還)
};

// ===========================================================================
// Capability Invocation Operation Enums
// 共通規約:
//   - rdi: 対象 Cap CPTR, rsi: Op 番号 (GENERIC_OP_DERIVE=0xDE81 共通対応)
//   - rdx..r9 / (CapMode=NONE 時の r12): payload[0..4] (または payload[0..5])
//   - r12 (CapMode!=NONE 時): 入力 Cap CPTR (in.slot)
//   - r13: 出力先空スロット CPTR (out.slot; 親 CNode に ObjectRights::CNode::INSERT 必須)
//   - 戻り値: rax=0 (または IPC_FLAG_ATTACH_CAP) / 負数は Tier1 エラー,
//            rsi=操作ステータス (Tier2: 0 / SYS_ERR_*), rdx..r12=追加戻り値
// ===========================================================================

enum class CNodeOp : std::uint32_t {
    // Copy:     CapMode=NONE, rdx=dest_cptr, r10=src_cptr, r8=new_rights
    //           -> out: (rsi=0) | req: dest親 INSERT, src DUPLICATE
    Copy     = 1,
    // Mint:     CapMode=NONE, rdx=dest_cptr, r10=src_cptr, r8=new_rights, r9=badge(mask_lo), r12=mask_hi
    //           -> out: (rsi=0) | req: dest親 INSERT, src DUPLICATE (badge/mask!=0 は未バッジ SendEndpoint/未マスク SendNotification のみ)
    Mint     = 2,
    // Delete:   CapMode=NONE, rdx=target_cptr
    //           -> out: (rsi=0) | req: target親 REMOVE
    Delete   = 5,
    // Revoke:   CapMode=NONE, rdx=target_cptr
    //           -> out: (rsi=0) | req: target REVOKE
    Revoke   = 6,
    // SetGuard: CapMode=NONE, rdx=target_cptr, r10=guard_val, r8=guard_size (0..63)
    //           -> out: (rsi=0) | req: target親 INSERT|REMOVE
    SetGuard = 8,
    // Identify: CapMode=NONE, rdx=target_cptr
    //           -> out: (rsi=0, rdx=packed_meta, r10=size) | req: target親 LOOKUP (走査時)
    Identify = 9,
    // Write:    CapMode=NONE, rdx=len (0..32), r10/r8/r9/r12=bytes[0..31]
    //           -> out: (rsi=0) | req: なし
    Write    = 10,
    // Derive:   CapMode=NONE, rdx=src_cptr, r10=requested_rights, r13=dest_cptr
    //           -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: receiver INSERT, out親 INSERT, src DUPLICATE
    Derive   = 11,
};

enum class TCBOp : std::uint32_t {
    // 1: reserved (eliminated: TCBOp::Configure; split into SetCSpace/SetVSpace/SetContext)
    // 2: reserved (eliminated: TCBOp::Resume)
    // 3: reserved (eliminated: TCBOp::Suspend)
    // SetFaultEp:     CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=exception_mask (0時は既定#PFのみ), r12=ep_cptr (SendEndpoint)
    //                 -> out: (rsi=0) | req: TCB CONFIGURE
    SetFaultEp       = 4,
    // 5: reserved (eliminated: TCBOp::BindExitNotif)
    // 6: reserved (eliminated: TCBOp::BindSchedNotif)
    // 7..9: reserved (eliminated)
    // CancelIPC:      CapMode=NONE -> out: (rsi=0) | req: TCB CANCEL_IPC
    CancelIPC        = 10,
    // GetCPUTime:     CapMode=NONE -> out: (rsi=0, rdx=total_cpu_tsc) | req: TCB READ_STATE
    GetCPUTime       = 11,
    // BindSchedNode:  CapMode=COPY/COPY_EXT(任意: NONEで解除), r12=sched_node_cptr
    //                 -> out: (rsi=0) | req: TCB BIND_SCHED_NODE, SchedNode USE
    BindSchedNode    = 12,
    // GetId:          CapMode=NONE -> out: (rsi=0, rdx=thread_id) | req: TCB READ_STATE
    GetId            = 13,
    // 14: reserved (eliminated: TCBOp::Yield)
    // 15: reserved (eliminated: TCBOp::Exit)
    // Derive:         CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //                 -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive           = 16,
    // SetCSpace:      CapMode=COPY/COPY_EXT(必須), r12=cnode_cptr
    //                 -> out: (rsi=0) | req: TCB CONFIGURE, in DUPLICATE
    SetCSpace        = 17,
    // SetVSpace:      CapMode=COPY/COPY_EXT(必須), r12=vspace_cptr (L4 PageTable/VSpace)
    //                 -> out: (rsi=0) | req: TCB CONFIGURE, in BIND_VSPACE
    SetVSpace        = 18,
    // SetContext:     CapMode=NONE, rdx=rip, r10=user_rsp
    //                 -> out: (rsi=0) | req: TCB SET_CONTEXT
    SetContext       = 19,
    // SetFaultNotif:  CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=mask_lo, r10=mask_hi, r12=send_notif_cptr (SendNotification)
    //                 -> out: (rsi=0) | req: TCB CONFIGURE
    SetFaultNotif    = 20,
    // ResumeFault:    CapMode=NONE
    //                 -> out: (rsi=0) | req: TCB SET_CONTEXT
    ResumeFault      = 21,
    // GetFaultInfo:   CapMode=NONE -> out: (rsi=0, rdx=vector, r10=error_code, r8=fault_addr, r9=rip, r12=rsp)
    //                 | req: TCB READ_STATE (BlockedOnFault のみ)
    GetFaultInfo     = 22,
};

inline constexpr std::uint32_t USER_FAULT_EXCEPTION_MASK =
    ~((1u << 2) | (1u << 8) | (1u << 18)); // NMI(2), #DF(8), #MC(18) を除外
inline constexpr std::uint32_t DEFAULT_FAULT_EP_MASK = (1u << 14);

struct TcbFaultInfo {
    std::uint64_t vector{0};
    std::uint64_t error_code{0};
    std::uint64_t fault_addr{0};
    std::uint64_t rip{0};
    std::uint64_t rsp{0};
};
static_assert(__is_trivially_copyable(TcbFaultInfo));
static_assert(sizeof(TcbFaultInfo) == 40);

enum class RecvNotificationOp : std::uint32_t {
    // Wait:                   CapMode=NONE -> out: (rsi=0, rdx=mask_lo, r10=mask_hi) | req: RecvNotification WAIT
    Wait                   = 1,
    // Poll:                   CapMode=NONE -> out: (rsi=0/SYS_ERR_WOULDBLOCK, rdx=mask_lo, r10=mask_hi) | req: RecvNotification WAIT
    Poll                   = 2,
    // CreateSendNotification: CapMode=NONE, rdx=req_rights, r10=mask_lo, r8=mask_hi, r13=dest_cptr
    //                         -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: CREATE_SEND & DUPLICATE, out親 INSERT
    CreateSendNotification = 3,
    // DeriveSendNotification: CapMode=COPY/COPY_EXT(必須), rdx=req_rights, r10=mask_lo, r8=mask_hi, r12=parent_send, r13=dest_cptr
    //                         -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: CREATE_SEND, parent DUPLICATE, out親 INSERT
    DeriveSendNotification = 4,
    // BindParent:             CapMode=COPY/COPY_EXT(必須), rdx=mask_lo, r10=mask_hi, r12=parent_send
    //                         -> out: (rsi=0) | req: BIND_PARENT
    BindParent             = 5,
    // UnbindParent:           CapMode=NONE -> out: (rsi=0) | req: BIND_PARENT
    UnbindParent           = 6,
    // Derive:                 CapMode=NONE/COPY/COPY_EXT, rdx=req_rights, r10=0, r12=parent(任意), r13=dest_cptr
    //                         -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive                 = 7,
};

enum class SendNotificationOp : std::uint32_t {
    // Signal: CapMode=NONE, rdx=mask_lo, r10=mask_hi -> out: (rsi=0) | req: なし
    Signal = 8,
    // Derive: CapMode=NONE/COPY/COPY_EXT, rdx=req_rights, r10=mask_lo, r8=mask_hi, r12=parent(任意), r13=dest_cptr
    //         -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive = 9,
};

enum class PTOp : std::uint32_t {
    // MapFrame: CapMode=COPY/COPY_EXT(必須), rdx=index, r10=page_offset, r8=MapFrameFlags, r12=frame_cptr
    //           -> out: (rsi=0) | req: PT MAP, frame Memory::READ (+要求フラグに応じ WRITE/EXECUTE/NOCACHE)
    MapFrame = 1,
    // MapTable: CapMode=COPY/COPY_EXT(必須), rdx=index, r12=child_pt_cptr
    //           -> out: (rsi=0) | req: parent PT MAP, child PT MAP
    MapTable = 2,
    MapChild = MapTable,
    // Unmap:    CapMode=NONE, rdx=index -> out: (rsi=0) | req: PT UNMAP
    Unmap    = 3,
    // Derive:   CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //           -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive   = 4,
};

namespace MapFrameFlags {
inline constexpr std::uint64_t NONE       = 0x00ULL;
inline constexpr std::uint64_t WRITABLE   = 0x01ULL;
inline constexpr std::uint64_t EXECUTABLE = 0x02ULL;
inline constexpr std::uint64_t NO_CACHE   = 0x10ULL;
} // namespace MapFrameFlags

enum class IOPTOp : std::uint32_t {
    // MapFrame: CapMode=COPY/COPY_EXT(必須), rdx=index, r10=page_offset, r8=IoMapFrameFlags, r12=frame_cptr
    //           -> out: (rsi=0) | req: IOPT MAP, frame Memory::READ/WRITE (per flags), !FRAME_FLAG_IS_DEVICE
    MapFrame = 1,
    // MapTable: CapMode=COPY/COPY_EXT(必須), rdx=index, r12=child_iopt_cptr
    //           -> out: (rsi=0) | req: parent IOPT MAP, child IOPT MAP
    MapTable = 2,
    // Unmap:    CapMode=NONE, rdx=index -> out: (rsi=0) | req: IOPT UNMAP
    Unmap    = 3,
    // Derive:   CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //           -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive   = 4,
};

namespace IoMapFrameFlags {
inline constexpr std::uint64_t NONE  = 0x00ULL;
inline constexpr std::uint64_t READ  = 0x01ULL;
inline constexpr std::uint64_t WRITE = 0x02ULL;
} // namespace IoMapFrameFlags

enum class RecvEndpointOp : std::uint32_t {
    // CreateSendEndpoint: CapMode=NONE, rdx=requested_rights, r10=badge, r8=mode, r13=dest_cptr
    //                     -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: RecvEP CREATE_SEND & DUPLICATE, out親 INSERT
    CreateSendEndpoint = 1,
    // DeriveSendEndpoint: CapMode=COPY/COPY_EXT(必須), rdx=requested_rights, r10=badge, r12=parent_send_ep_cptr, r13=dest_cptr
    //                     -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: RecvEP CREATE_SEND, parent DUPLICATE, out親 INSERT
    DeriveSendEndpoint = 2,
    // BindNotification:   CapMode=COPY/COPY_EXT(必須), rdx=mask_lo, r10=mask_hi, r12=send_notif_cptr (SendNotification)
    //                     -> out: (rsi=0) | req: RecvEP BIND_NOTIF
    BindNotification   = 3,
    // UnbindNotification: CapMode=NONE -> out: (rsi=0) | req: RecvEP BIND_NOTIF
    UnbindNotification = 4,
};

enum class RamOp : std::uint32_t {
    // Retype:  CapMode=NONE, rdx=CapType, r10=arg, r13=dest_cptr
    //          -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: Ram RETYPE, out親 INSERT
    Retype  = 1,
    // Slice:   CapMode=NONE, rdx=page_count (0で残り全量), r13=dest_cptr
    //          -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: Ram SLICE, out親 INSERT
    Slice   = 2,
    // Reset:   CapMode=NONE -> out: (rsi=0) | req: Ram RESET
    Reset   = 3,
    // GetInfo: CapMode=NONE -> out: (rsi=0, rdx=total_bytes, r10=remaining_bytes, r8=remaining_pages) | req: なし
    GetInfo = 4,
    // Derive:  CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //          -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive  = 5,
};

enum class SchedNodeOp : std::uint32_t {
    // Switch:    target = A_cap (req: SchedNode USE, GRANT), CapMode=COPY/COPY_EXT, r12=B_cap (req: SchedNode USE, DUPLICATE, GRANT),
    //            rdx=time_limit_us (0でBの既存RemainingTimeを維持) -> out: (rsi=0 または同期エラーコード)
    Switch    = 1,
    // BindNotif: CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=mask_lo, r10=mask_hi, r12=send_notif_cptr (SendNotification)
    //            -> out: (rsi=0) | req: SchedNode BIND_NOTIF
    BindNotif = 4,
    // Derive:    CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //            -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive    = 5,
    // GetState:  CapMode=NONE, rdx=0 (reserved)
    //            -> out: (rsi=0, rdx=packed_meta, r10=remaining_us) | req: SchedNode READ_STATE
    GetState  = 6,
};

enum class IRQOp : std::uint32_t {
    // SetNotification: CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=mask_lo, r10=mask_hi, r12=send_notif_cptr (SendNotification)
    //                  -> out: (rsi=0) | req: IRQHandler SET_NOTIFICATION
    SetNotification = 1,
    // ConfigureBudget: CapMode=NONE, rdx=budget_us, r10=per_irq_limit_us
    //                  -> out: (rsi=0) | req: IRQHandler CONFIGURE_BUDGET
    ConfigureBudget = 2,
    // Trigger:         CapMode=NONE -> out: (rsi=0) | req: IRQHandler TRIGGER
    Trigger         = 3,
    // Derive:          CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //                  -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive          = 4,
    // SetBudgetNotif:  CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=mask_lo, r10=mask_hi, r12=send_notif_cptr (SendNotification)
    //                  -> out: (rsi=0) | req: IRQHandler CONFIGURE_BUDGET
    SetBudgetNotif  = 5,
    // BindSchedNode:   CapMode=COPY/COPY_EXT(任意: NONEで解除), r12=sched_node_cptr
    //                  -> out: (rsi=0) | req: IRQHandler BIND_SCHED_NODE, SchedNode USE
    BindSchedNode   = 6,
    // Ack:             CapMode=NONE -> out: (rsi=0) | req: IRQHandler ACK
    Ack             = 7,
};

enum class IOPortOp : std::uint32_t {
    // Create: CapMode=NONE, rdx=base_port, r10=port_count, r13=dest_cptr
    //         -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: IOPort DUPLICATE, out親 INSERT
    Create = 1,
    // In:     CapMode=NONE, rdx=port, r10=width(1/2/4) -> out: (rsi=0, rdx=value) | req: IOPort PORT_IN
    In     = 2,
    // Out:    CapMode=NONE, rdx=port, r10=width(1/2/4), r8=value -> out: (rsi=0) | req: IOPort PORT_OUT
    Out    = 3,
    // Derive: CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //         -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive = 4,
};

enum class FrameOp : std::uint32_t {
    // GetPhys:        CapMode=NONE -> out: (rsi=0, rdx=phys_base) | req: Memory::READ
    GetPhys        = 1,
    // GetSize:        CapMode=NONE -> out: (rsi=0, rdx=byte_size) | req: Memory::READ
    GetSize        = 2,
    // Derive:         CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    //                 -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: out親 INSERT, parent DUPLICATE
    Derive         = 3,
    // DeriveSubFrame: CapMode=NONE, rdx=offset_pages, r10=count_pages, r8=req_rights, r13=dest_cptr
    //                 -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: Frame DUPLICATE & Memory::SUB_FRAME, out親 INSERT
    DeriveSubFrame = 4,
};

enum class DeviceControlOp : std::uint32_t {
    // GetGroupCount:       CapMode=NONE -> out: (rsi=0, rdx=group_count, r10=iommu_pt_levels, r8=iommu_enabled)
    GetGroupCount       = 1,
    // GetGroupDeviceCount: CapMode=NONE, rdx=group_id -> out: (rsi=0, rdx=dev_count)
    GetGroupDeviceCount = 2,
    // GetGroupDeviceInfo:  CapMode=NONE, rdx=group_id, r10=index -> out: (rsi=0, rdx=segment_bdf, r10=vendor_device_id, r8=class_code, r9=device_flags)
    GetGroupDeviceInfo  = 3,
    // CreateGroup:         CapMode=NONE, rdx=group_id, r13=dest_cptr -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0)
    CreateGroup         = 4,
    // Derive:              CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    Derive              = 5,
    // GetLegacyIrqInfo:    CapMode=NONE -> out: (rsi=0, rdx=ioapic_count, r10=max_gsi_exclusive) | req: ENUMERATE
    GetLegacyIrqInfo    = 6,
    // ConfigureLegacyIrq:  CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=gsi, r10=flags, r12=irq_handler_cptr
    //                      -> out: (rsi=0) | req: CONFIGURE_LEGACY_IRQ, in: IRQHandler::BIND_HW_IRQ & DUPLICATE
    ConfigureLegacyIrq  = 7,
};

namespace DeviceInfoFlags {
inline constexpr std::uint64_t FLR_CAPABLE = 1ULL << 0; // is_pcie && has_flr && pcie_cap_offset != 0
inline constexpr std::uint64_t IS_PCIE     = 1ULL << 1;
inline constexpr std::uint64_t HAS_MSI     = 1ULL << 2;
inline constexpr std::uint64_t HAS_MSIX    = 1ULL << 3;
} // namespace DeviceInfoFlags

namespace LegacyIrqFlags {
inline constexpr std::uint64_t LEVEL            = 1ULL << 0; // 1=Level, 0=Edge
inline constexpr std::uint64_t ACTIVE_LOW       = 1ULL << 1; // 1=Active-Low, 0=Active-High
inline constexpr std::uint64_t USE_MADT_DEFAULT = 1ULL << 2; // 1=apply MADT ISO or ACPI default
} // namespace LegacyIrqFlags

enum class CpuControlOp : std::uint32_t {
    // GetCpuCount: CapMode=NONE -> out: (rsi=0, rdx=online_cpu_count, r10=bsp_cpu_id) | req: READ_INFO
    GetCpuCount = 1,
    // CreateCore:  CapMode=NONE, rdx=cpu_id, r13=dest_cptr -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0)
    //              | req: CREATE_CORE, DUPLICATE, out親 INSERT
    CreateCore  = 2,
    // Derive:      標準 Derive
    Derive      = 3,
};

enum class CpuCoreOp : std::uint32_t {
    // GetInfo:          CapMode=NONE -> out: (rsi=0, rdx=cpu_id, r10=apic_id, r8=flags) | req: READ_INFO
    GetInfo          = 1,
    // BindBaseSched:    CapMode=COPY/COPY_EXT(任意: NONEで解除), r12=sched_node_cptr -> out: (rsi=0)
    //                   | req: BIND_BASE_SCHED, in: SchedNode::USE & DUPLICATE
    BindBaseSched    = 2,
    // CreateIrqHandler: CapMode=NONE, rdx=vector, r13=dest_cptr -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0)
    //                   | req: CREATE_IRQ, DUPLICATE, out親 INSERT
    CreateIrqHandler = 3,
    // Derive:           標準 Derive
    Derive           = 4,
};

namespace CpuCoreFlags {
inline constexpr std::uint64_t BSP = 1ULL << 0;
} // namespace CpuCoreFlags

enum class IommuGroupOp : std::uint32_t {
    // BindIOAS:             CapMode=COPY/COPY_EXT(必須), r12=root_iopt_cptr -> out: (rsi=0) | req: BIND_IOAS, iopt BIND_GROUP
    BindIOAS             = 1,
    // UnbindIOAS:           CapMode=NONE -> out: (rsi=0) | req: BIND_IOAS
    UnbindIOAS           = 2,
    // CreateDevice:         CapMode=NONE, rdx=segment_bdf, r13=dest_cptr -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: CREATE_DEVICE
    CreateDevice         = 3,
    // SetFaultNotification: CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=mask_lo, r10=mask_hi, r12=send_notif_cptr (SendNotification)
    //                       -> out: (rsi=0) | req: SET_FAULT_NOTIF
    SetFaultNotification = 4,
    // GetLastFault:         CapMode=NONE -> out: (rsi=0, rdx=fault_addr, r10=fault_info) | req: SET_FAULT_NOTIF
    GetLastFault         = 5,
    // Derive:               CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    Derive               = 6,
};

enum class DeviceOp : std::uint32_t {
    // SetBusMaster:   CapMode=NONE, rdx=enable(0/1) -> out: (rsi=0) | req: BUS_MASTER
    SetBusMaster   = 1,
    // DeriveBarFrame: CapMode=NONE, rdx=bar_idx, r13=dest_cptr -> out: rax|=IPC_FLAG_ATTACH_CAP, (rsi=0) | req: MAP_BAR
    DeriveBarFrame = 2,
    // ReadConfig:     CapMode=NONE, rdx=offset, r10=width(1/2/4) -> out: (rsi=0, rdx=value) | req: CONFIG_READ
    ReadConfig     = 3,
    // WriteConfig:    CapMode=NONE, rdx=offset, r10=width(1/2/4), r8=value -> out: (rsi=0) | req: CONFIG_WRITE
    WriteConfig    = 4,
    // Reset:          CapMode=NONE, rdx=phase(0: initiate FLR, 1: restore cached BARs after 100ms) -> out: (rsi=0) | req: RESET
    Reset          = 5,
    // ConfigureMsi:   CapMode=COPY/COPY_EXT(任意: NONEで解除), rdx=msi_index, r12=irq_handler_cptr -> out: (rsi=0) | req: CONFIGURE_IRQ
    ConfigureMsi   = 6,
    // Derive:         CapMode=NONE/COPY/COPY_EXT, rdx=requested_rights, r10=badge, r12=parent(任意), r13=dest_cptr
    Derive         = 7,
};

constexpr std::uint32_t GENERIC_OP_DERIVE = 0xDE81U;

// 9-Register IPC control word (rax) definitions
// Bits [2:0]  : Syscall (1..4)
// Bit  [3]    : IPC_FLAG_NONBLOCK
// Bits [5:4]  : IpcSendCapMode (r12 role & transfer mode)
//               Note: COPY_EXT (=2) is interpreted contextually:
//                 - Syscall::Call              -> COPY_REVOKE (auto-revoked on Reply)
//                 - Syscall::Reply / ReplyRecv -> COPY_DELETE (Copy-then-Delete: 転送成否（受信スロット有無や自己返還抑止）に関わらず Reply 時に送信元スロットを削除する)
// Bits [63:6] : Reserved (must be 0)
enum class IpcSendCapMode : std::uint64_t {
    NONE        = 0,
    COPY        = 1,
    COPY_EXT    = 2, // Call: COPY_REVOKE / Reply, ReplyRecv: COPY_DELETE
    COPY_REVOKE = COPY_EXT,
    COPY_DELETE = COPY_EXT,
    RESERVED    = 3,
};

constexpr std::uint64_t SYSCALL_NUM_MASK       = 0x7ULL;
constexpr std::uint64_t SYSCALL_FLAG_NONBLOCK  = (1ULL << 3);
constexpr std::uint64_t IPC_FLAG_NONBLOCK      = SYSCALL_FLAG_NONBLOCK;
constexpr std::uint64_t IPC_CAP_MODE_SHIFT     = 4;
constexpr std::uint64_t IPC_CAP_MODE_MASK      = (0x3ULL << IPC_CAP_MODE_SHIFT);
constexpr std::uint64_t IPC_CTRL_RESERVED_MASK = ~0x3FULL;

inline constexpr std::uint64_t pack_ipc_ctrl(Syscall sys_num, bool nonblock = false,
                                             IpcSendCapMode cap_mode = IpcSendCapMode::NONE) {
    return (static_cast<std::uint64_t>(sys_num) & SYSCALL_NUM_MASK) |
           (nonblock ? SYSCALL_FLAG_NONBLOCK : 0ULL) |
           ((static_cast<std::uint64_t>(cap_mode) & 0x3ULL) << IPC_CAP_MODE_SHIFT);
}

inline constexpr bool is_nonblock(std::uint64_t rax) {
    return (rax & SYSCALL_FLAG_NONBLOCK) != 0;
}

inline constexpr IpcSendCapMode get_ipc_cap_mode(std::uint64_t rax) {
    return static_cast<IpcSendCapMode>((rax & IPC_CAP_MODE_MASK) >> IPC_CAP_MODE_SHIFT);
}

inline constexpr bool has_reserved_ctrl_bits(std::uint64_t rax) {
    return (rax & IPC_CTRL_RESERVED_MASK) != 0;
}

// Capability transfer return flag (rax bit 16)
constexpr std::uint64_t IPC_FLAG_ATTACH_CAP   = (1ULL << 16); // return rax (bit 16)

} // namespace oz
