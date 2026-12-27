# OZ OS SMP Fine-Grained Lock Ordering Specification
# Derived from Issues 0138, 0139, 0140, 0141, 0143, 0145 (2026-12-27).
#
# Verified by: python3 tools/check_lock_graph.py kernel/src/utils/lock_graph.dsl

# =============================================================================
# 1. Lock Class Declarations
# =============================================================================

# Rank 0: Per-CPU user-mode execution lock
class ExecLock [order: total, proof: "CpuId ascending (normally 1 CPU per Tx)"]

# Rank 1: Per-slot 1B spinlock embedded in CdtHeader
class CapSlot [order: total, proof: "Arbitrary pair in CNode Copy/Mint/Derive ordered by address (0138/0140)"]

# Rank 2: Object state locks
class Ram [order: partial, proof: "RamObject slice tree (parent -> child); parent link immutable after creation"]
class PageTable [order: partial, proof: "CPU PageTable hierarchy (parent L4 -> child L1); same-level by address"]
class IOPageTable [order: partial, proof: "IOMMU PageTable hierarchy (parent -> child); same-level by address"]
class Endpoint
class IommuGroupEntry
class PciDeviceEntry
class IoApicGsiEntry
class IRQHandler

# Rank 3: Notification hierarchy
class Notification [order: partial, proof: "Radix-128 hierarchy (child -> parent) bottom-up; acyclic tree"]

# Rank 4: SchedNode state (ordered before TCB after Issue 0145)
class SchedNode [order: partial, proof: "Lexicographical (sub_rank: chain -> other, then address ascending)"]

# Rank 5: TCB state
class TCB [order: partial, proof: "Lexicographical (sub_rank: chain -> other, then address ascending)"]

# Rank 6: Per-object 1B CDT root lock embedded in CdtHeader
class CdtRoot [order: total, proof: "Multiple CDT roots ordered by address ascending (0140)"]

# Rank 7: Leaf hardware locks (must not acquire any other lock while held)
class Vtd [leaf]
class IoApicMmio [leaf]
class Serial [leaf, any_parent]

# =============================================================================
# 2. Reusable Helpers
# =============================================================================

helper CdtSingle
  CdtRoot
end

helper CdtPair
  CdtRoot(first)
  CdtRoot(second)
end

# =============================================================================
# 3. Transactions (Tx)
# =============================================================================

# --- Tx 0: Capability Lookup (0139) ---
tx Invocation_Tx0_Lookup
  CapSlot
end

# --- CNode Operations (0140 §2.2) ---
tx CNode_Copy_Mint_Derive
  CapSlot(first)
  CapSlot(second)
  call CdtPair
end

tx CNode_Delete_SetGuard
  CapSlot
  call CdtSingle
end

# --- Ram Operations (0140 §2.2, §2.5) ---
tx Ram_Slice
  CapSlot
  Ram(parent)
  Ram(child)
  call CdtSingle
end

tx Ram_Retype
  CapSlot
  Ram
  call CdtSingle
end

tx Ram_Reset_SetFlag
  Ram
end

tx Ram_Reset_Finalize
  Ram
end

# --- PageTable / IOPageTable Operations (0140 §2.2, 0141 §2.3) ---
tx PageTable_Map
  CapSlot
  PageTable(parent)
  PageTable(child)
  call CdtSingle
end

tx PageTable_Unmap_Tx1
  PageTable(parent)
  call CdtSingle
end

tx PageTable_Unmap_Tx2_ParentWalkHop
  PageTable
end

tx IOPageTable_Map
  CapSlot
  IOPageTable(parent)
  IOPageTable(child)
  call CdtSingle
  Vtd
end

tx IOPageTable_Unmap
  IOPageTable(parent)
  call CdtSingle
  Vtd
end

# --- Endpoint Operations (0140 §2.2, 0145) ---
tx Endpoint_Call_Send_Recv_ReplyRecv
  Endpoint
  TCB(chain_first)
  TCB(chain_second)
  TCB(other_first)
  TCB(other_second)
  call CdtSingle
end

tx Endpoint_BindNotification
  CapSlot
  Endpoint
  call CdtSingle
end

tx Endpoint_Recv_NotifySenderSched
  SchedNode(chain_first)
  TCB(chain_first)
end

# --- Notification Operations & Deferred Doorbell (0140 §2.2, §2.4, 0145) ---
tx Notification_Wait_Signal_BindParent
  Notification(child)
  Notification(parent)
  TCB(chain_first)
  call CdtSingle
end

tx Notification_BindParent_Wait
  CapSlot
  Notification
  TCB(chain_first)
  call CdtSingle
end

tx Notification_Signal_SchedReadyHop
  SchedNode(chain_first)
  TCB(chain_first)
end

tx DeferredSignal_Tx3
  Notification(child)
  Notification(parent)
  TCB(chain_first)
end

# --- IRQHandler / Device / IOAPIC Operations (0140 §2.2, 0143 §2.4-2.5, 0145) ---
tx IRQHandler_HandleTrap
  IRQHandler
  SchedNode(chain_first)
  TCB(chain_first)
end

tx IRQHandler_BindSchedNode
  CapSlot
  IRQHandler
  SchedNode(chain_first)
  call CdtSingle
end

tx IRQHandler_SetNotification
  CapSlot
  IRQHandler
  call CdtSingle
end

tx PciDevice_ConfigureMsi
  CapSlot
  PciDeviceEntry
  IRQHandler
  Vtd
  unlock Vtd
  call CdtSingle
end

tx DeviceControl_ConfigureLegacyIrq
  CapSlot
  IoApicGsiEntry
  IRQHandler
  Vtd
  unlock Vtd
  IoApicMmio
  unlock IoApicMmio
  call CdtSingle
end

tx IRQHandler_MaskUnmask
  IRQHandler
  IoApicMmio
end

tx IommuGroup_BindIOAS
  CapSlot
  IommuGroupEntry
  IOPageTable
  Vtd
  unlock Vtd
  call CdtSingle
end

tx Device_SetBusMaster
  IommuGroupEntry
  PciDeviceEntry
end

tx Revoke_Tx2_IommuGroup
  IommuGroupEntry
  PciDeviceEntry
  unlock PciDeviceEntry
  IOPageTable
  Vtd
  unlock Vtd
  call CdtSingle
end

# --- SchedNode Operations & Unwind 2-Phase Relock (0140 §2.2-2.3, 0145) ---
tx SchedNode_BindTCB
  CapSlot
  SchedNode(chain_first)
  TCB(chain_first)
  call CdtSingle
end

tx SchedNode_Switch
  SchedNode(chain_first)
  SchedNode(chain_second)
  SchedNode(other_first)
  SchedNode(other_second)
  TCB(chain_first)
  call CdtPair
end

tx SchedNode_Unwind_Tx1
  SchedNode(chain_first)
end

tx SchedNode_Unwind_Tx2
  SchedNode(chain_first)
  SchedNode(chain_second)
  TCB(chain_first)
end

# --- TCB CancelIPC 2-Phase Relock (0140 §2.3) ---
tx TCB_CancelIPC_Tx1
  TCB(chain_first)
end

tx TCB_CancelIPC_Tx2_Endpoint
  Endpoint
  TCB(chain_first)
end

tx TCB_CancelIPC_Tx2_Notification
  Notification
  TCB(chain_first)
end

# --- Revoke / Ram::Reset 2-Phase Relock (0140 §2.3) ---
tx Revoke_Tx1_BatchCollect
  CdtRoot
end

tx Revoke_Tx2_CapSlot
  CapSlot
  call CdtSingle
end

tx Revoke_Tx2_PageTable
  PageTable
  call CdtSingle
end

tx Revoke_Tx2_IOPageTable
  IOPageTable
  call CdtSingle
  Vtd
end

tx Revoke_Tx2_TCB
  TCB(chain_first)
  call CdtSingle
end

tx Revoke_Tx2_SchedNode
  SchedNode(chain_first)
  call CdtSingle
end

tx Revoke_Tx2_SchedTcbBinding
  SchedNode(chain_first)
  TCB(chain_first)
  call CdtSingle
end

tx Revoke_Tx2_Notification
  Notification
  call CdtSingle
end

tx Revoke_Tx2_IRQHandler
  IRQHandler
  call CdtSingle
end

tx Revoke_Tx2_PciDevice
  PciDeviceEntry
  IRQHandler
  Vtd
  unlock Vtd
  call CdtSingle
end

tx Revoke_Tx2_IoApicGsi
  IoApicGsiEntry
  IRQHandler
  IoApicMmio
  unlock IoApicMmio
  Vtd
  unlock Vtd
  call CdtSingle
end

# --- ExecLock & BaseDomain Operations (0141 §2.1, 0143 §2.3, 0145) ---
# After Issue 0145 (SchedNode::thread removed, CallNode::call_leaf added),
# SchedNode (Rank 4) precedes TCB (Rank 5), so dispatch/remote-stop lock directly in order.
tx DispatchToUser_Exit
  ExecLock
  SchedNode(chain_first)
  SchedNode(other_first)
  TCB(chain_first)
  TCB(other_first)
end

tx RemoteStop_ModifyActiveChain_Tx2
  ExecLock
  SchedNode(chain_first)
  SchedNode(other_first)
  TCB(chain_first)
  TCB(other_first)
end

tx CpuCore_BindBaseSched_Tx2
  ExecLock
  CapSlot
  SchedNode(chain_first)
  SchedNode(other_first)
  call CdtSingle
end

tx MultiCore_ExecLock
  ExecLock(first)
  ExecLock(second)
end

# --- Leaf Hardware Logging ---
tx SerialDebugLog
  Serial
end
