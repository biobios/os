# OZ OS SMP Fine-Grained Lock Ordering Specification
# Derived from Issues 0138, 0139, 0140, 0141, 0143 (2026-12-26).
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

# Rank 4: TCB state
class TCB [order: partial, proof: "Lexicographical (sub_rank: chain -> other, then address ascending)"]

# Rank 5: SchedNode state
class SchedNode [order: partial, proof: "Lexicographical (sub_rank: chain -> other, then address ascending)"]

# Rank 6: Per-object 1B CDT root lock embedded in CdtHeader
class CdtRoot [order: total, proof: "Multiple CDT roots ordered by address ascending (0140)"]

# Rank 7: Leaf hardware locks (must not acquire any other lock while held)
class Vtd [leaf]
class Serial [leaf]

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

# --- Endpoint Operations (0140 §2.2) ---
tx Endpoint_Call_Send_Recv_ReplyRecv
  Endpoint
  TCB(chain_first)
  TCB(chain_second)
  TCB(other_first)
  TCB(other_second)
  SchedNode(chain_first)
  call CdtSingle
end

# --- Notification Operations & Deferred Doorbell (0140 §2.2, §2.4) ---
tx Notification_Wait_Signal_BindParent
  Notification(child)
  Notification(parent)
  TCB(chain_first)
  SchedNode(chain_first)
  call CdtSingle
end

tx DeferredSignal_Tx3
  Notification(child)
  Notification(parent)
  TCB(chain_first)
  SchedNode(chain_first)
end

# --- IRQHandler / Device / IOAPIC Operations (0140 §2.2, 0143 §2.4-2.5) ---
tx IRQHandler_HandleTrap
  IRQHandler
  SchedNode(chain_first)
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
  call CdtSingle
end

tx IommuGroup_BindIOAS
  CapSlot
  IommuGroupEntry
  call CdtSingle
  Vtd
end

# --- SchedNode Operations & Unwind 2-Phase Relock (0140 §2.2-2.3) ---
tx SchedNode_BindTCB
  CapSlot
  TCB(chain_first)
  SchedNode(chain_first)
  call CdtSingle
end

tx SchedNode_Switch
  SchedNode(chain_first)
  SchedNode(chain_second)
  SchedNode(other_first)
  SchedNode(other_second)
  call CdtPair
end

tx SchedNode_Unwind_Tx1
  SchedNode(chain_first)
end

tx SchedNode_Unwind_Tx2
  SchedNode(chain_first)
  SchedNode(chain_second)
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
  Vtd
  unlock Vtd
  call CdtSingle
end

# --- ExecLock & BaseDomain Operations (0141 §2.1, 0143 §2.3) ---
# NOTE: DispatchToUser walks SchedNode -> TCB; if SchedNode is released before
# locking TCB (separate hops under ExecLock), no R5->R4 edge is created.
tx DispatchToUser_Exit_SplitHop
  ExecLock
  SchedNode(chain_first)
  SchedNode(other_first)
  unlock SchedNode(other_first)
  unlock SchedNode(chain_first)
  TCB(chain_first)
  TCB(other_first)
end

tx RemoteStop_ModifyActiveChain_Tx2
  ExecLock
  TCB(chain_first)
  TCB(other_first)
  SchedNode(chain_first)
  SchedNode(other_first)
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
