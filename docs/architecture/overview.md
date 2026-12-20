# OZ OS アーキテクチャ概要

## 1. 概要とドキュメント構成

OZ OS は、Capability ベースのマイクロカーネル OS である。本ドキュメントシリーズは、実装の詳細から切り離された **OZ OS の設計意図（アーキテクチャ上の概念・原則・責務境界）** を記述する。

`overview.md` はシリーズ全体の入口として、設計哲学、並行性・ロック前提、エラー処理方針、および各文書を横断する基本用語を定義する。

| # | ドキュメント | 主な対象範囲 |
| - | --- | --- |
| 1 | `overview.md`（本書） | OS 全体の設計哲学、並行性・ロック前提、エラー処理方針、用語集 |
| 2 | [capability_and_cdt.md](./capability_and_cdt.md) | Capability、CNode / CPTR、CDT、所有権・参照カウント、Delete と Revoke のセマンティクス |
| 3 | [abi_and_syscall.md](./abi_and_syscall.md) | Syscall / Invocation ABI、オブジェクト操作の契約、引数・権限検証の境界 |
| 4 | [sched_and_execution.md](./sched_and_execution.md) | SchedNode、SchedDomain、TCB、Per-CPU 単一カーネルスタック、ディスパッチ／アンワインド、Scheduler |
| 5 | [ipc_and_sync.md](./ipc_and_sync.md) | Endpoint、Notification、呼び出し連鎖における SchedNode 駆動、IPC ベースのフォールト処理 |
| 6 | [memory_and_vspace.md](./memory_and_vspace.md) | RamObject、Frame、VSpace、PageTableObject、TLB 一貫性方針 |
| 7 | [device_and_iommu.md](./device_and_iommu.md) | DeviceControl / IommuGroup / Device、IOPageTableObject / IOAS、DMA 保護、IRQHandler、IOPort |

具体的なハードウェア固有仕様（アーキテクチャ依存のページテーブル形式や特定の IOMMU 仕様など）は各詳細ドキュメントに委ね、本書ではアーキテクチャ非依存の原則を中心に扱う。

## 2. 設計哲学

OZ OS のアーキテクチャは、以下の 4 つの基本原則に基づく。

### 2.1 Capability による最小権限制御

すべてのカーネル資源およびハードウェア資源へのアクセスは、権限付き参照である **Capability** を通じて表現する。プロセスやスレッドは暗黙のグローバル権限を持たず、自身が保持する Capability の範囲内でのみ操作を実行できる。

この保護境界は CPU の仮想記憶空間（VSpace）や Capability 空間（CSpace）にとどまらず、IOMMU によるデバイスの DMA 隔離にも適用される。権限のないメモリアクセスや DMA は、カーネルとハードウェアの保護境界で遮断する。

### 2.2 ポリシーとメカニズムの徹底分離

カーネルは資源保護と最小限の実行・通信メカニズムに徹し、資源配分や運用方針（ポリシー）はすべてユーザ空間へ分離する。

- **カーネルの責務（メカニズム）**:
  - 保護境界の強制（アドレス空間・CSpace・IOMMU による DMA 隔離）
  - 最小限の同期・IPC プリミティブ（Endpoint / Notification）
  - 実行権の委譲・ディスパッチ機構（SchedNode / ディスパッチ）
  - ハードウェア割り込みの捕捉とユーザ空間への通知
- **ユーザ空間の責務（ポリシー）**:
  - プロセス・スレッドのスケジューリング戦略
  - 物理／仮想メモリ管理とページング戦略
  - フォールト処理
  - デバイスドライバおよび各種システムサービス

### 2.3 すべての Capability のエミュレート可能性（透過性）

すべての Capability は、呼び出し側から実体かエミュレートかを区別できない形で、ユーザ空間により透過的にエミュレート・仲介（interpose）できることを基本原則とする。

通常のオブジェクト操作はユーザ空間 IPC と共通の Invocation ABI を用いることで `SendEndpoint` 等による透過的な差し替えを可能とする。また、`CNode` や `RecvEndpoint` のように単純な `SendEndpoint` 置換では表現できない特殊な役割を持つ Capability についても、エミュレート可能とするための仕組みを許容・想定する。

### 2.4 カーネル内動的ヒープの排除と明示的資源管理

カーネルは起動完了後に暗黙の動的メモリ確保（カーネル内汎用ヒープ）を行わない。

- **起動時の固定資源付与**: ハードウェア由来の固定資源（IRQ、I/O ポート、デバイス制御権限、初期物理メモリを表す `RamObject` 等）は、起動時に初期プロセス（Root Server）へ Capability として付与される。
- **起動後の明示的生成（Retype）**: それ以降のカーネルオブジェクト生成は、すべてユーザ空間が所有する `RamObject` からの明示的な Retype 操作によって賄う。これにより、カーネルオブジェクトの消費メモリは常にユーザ空間の資源会計下に置かれる。

## 3. 並行性・ロック前提

### 3.1 Per-CPU 単一カーネルスタックと非プリエンプティブ完走

各 CPU コアは専用の単一カーネルスタックを持つ。カーネル空間での実行（システムコール処理・例外処理・割り込み処理）はすべて割り込み禁止（非プリエンプティブ）の状態で行い、カーネル内でコンテキストを退避して待機することなく処理を完走させる。

割り込みを有効化して外部イベントを待機するのは、実行すべきスレッドが存在しないときのアイドルループのみである。

### 3.2 マスク不能な致命的例外・割り込み

カーネル内非プリエンプティブ原則の例外として、マスク不能な致命的ハードウェア例外・割り込み（NMI 等）は通常のカーネルスタックとは独立した専用スタックで捕捉する。これらは回復不能な異常として扱い、通常のカーネル処理へ復帰させず即座に `kernel_panic` によって停止する。

### 3.3 SMP 前提と排他制御の位置づけ

OZ OS はマルチコア（SMP）環境での動作を前提とする。一方で、カーネル内部で採用する具体的な排他制御方式（グローバルロックか細粒度ロックか等）はカーネル内部の実装戦略とし、本ドキュメントでは固定しない。

アーキテクチャ上の前提として保証するのは、複数コアからの並行要求下でも各カーネルオブジェクト操作の整合性と原子的遷移が維持されること、および単一コア上のカーネル実行が非プリエンプティブであることである。

## 4. エラー処理方針

カーネルはフリースタンディング環境であり、言語例外（C++ 例外）に依存せず、すべてのエラーを明示的なエラーコード返却、状態遷移、または `kernel_panic` によって扱う。異常の性質に応じて、以下の 3 層で明確に境界を分ける。

### 4.1 カーネル内部の不変条件違反・基盤の致命的異常（`kernel_panic`）

カーネル自身のバグ検出、内部データ構造の不変条件違反、起動時必須情報の欠損、IOMMU 制御基盤のハードウェア障害など、カーネル基盤の前提そのものが崩れた場合は、サイレントフォールバックを行わず即座に `kernel_panic` でシステムを停止する（Fail-fast 原則）。

### 4.2 ユーザ空間からの不正なシステムコール要求（エラーコード返却）

不正な引数、権限不足、対象オブジェクトの型・状態不整合、メモリやスロットのリソース不足など、ユーザ空間からのシステムコール要求に起因するエラーでは絶対に `kernel_panic` しない。カーネルの状態を壊すことなく検証で弾き、規定のエラーコード（`SYS_ERR_*`）を返却する。

### 4.3 ユーザ空間の例外・フォールトおよびデバイス異常（隔離と通知）

ユーザ空間の実行中に発生した CPU 例外・フォールト（ページフォールトや不正コンテキスト等）によってカーネルが `kernel_panic` することはない。カーネルは当該スレッドを隔離し、Fault Endpoint / Fault Notification を通じてユーザ空間のハンドラへ委譲するか、ハンドラ未設定の場合は対象スレッドを停止する。

同様に、ユーザ空間ドライバが制御するデバイスの不正な DMA アクセス等の異常も、IOMMU によるハードウェア隔離で遮断したうえで、Notification 等を通じてユーザ空間へ通知する。

## 5. 用語集

### 権限・構造

- **Capability**: カーネルオブジェクトまたはハードウェア資源に対する、権限（Rights）付きの参照トークン。詳細は [capability_and_cdt.md](./capability_and_cdt.md)。
- **CNode**: Capability を格納するスロット配列を持つカーネルオブジェクト。階層化することで CSpace を構成する。詳細は [capability_and_cdt.md](./capability_and_cdt.md)。
- **CSpace**: あるプロセス／スレッドから参照可能な Capability 空間全体。ルート `CNode` を頂点とする木構造として表現される。詳細は [capability_and_cdt.md](./capability_and_cdt.md)。
- **CPTR (Capability Pointer)**: CSpace 内の特定のスロットをビット列のパスで指定するアドレス表現。詳細は [capability_and_cdt.md](./capability_and_cdt.md)。
- **CDT (Capability Derivation Tree)**: Capability 間の派生（親子）関係を管理する木構造。`Revoke` による配下 Capability の一括失効と、`Delete` 時のライフサイクル管理を担う。詳細は [capability_and_cdt.md](./capability_and_cdt.md)。
- **Root Server**: カーネルのブート完了後に最初に起動されるユーザ空間の初期プロセス。起動時に付与されるすべての初期資源 Capability を受け取り、ユーザ空間のシステム構築を起点として担う。

### ABI・IPC

- **Syscall**: ユーザ空間からカーネルへ制御を移す最小限のシステムコール群（Call / ReplyRecv / Recv / Reply）。詳細は [abi_and_syscall.md](./abi_and_syscall.md)。
- **Invocation**: 対象 Capability に対して操作番号と引数を渡して実行する統一的な操作モデル。カーネルオブジェクト操作とユーザ空間 IPC が共通の ABI を共有する。詳細は [abi_and_syscall.md](./abi_and_syscall.md)。
- **Endpoint (`RecvEndpoint` / `SendEndpoint`)**: 同期メッセージパッシング（IPC）の通信端点。受信・管理側を表す `RecvEndpoint` と、呼び出し・送信側およびバッジ保持を表す `SendEndpoint` に分かれる。詳細は [ipc_and_sync.md](./ipc_and_sync.md)。
- **Badge**: `SendEndpoint` や `Notification` などの Capability に付与される識別値。受信側が呼び出し元や通知元を判別するために用いる。詳細は [ipc_and_sync.md](./ipc_and_sync.md)。
- **Notification**: 非同期のビットマスク信号（シグナル）を蓄積・待機するための同期プリミティブ。割り込み通知やフォールト通知、イベント集約に用いる。詳細は [ipc_and_sync.md](./ipc_and_sync.md)。
- **Fault Endpoint / Fault Notification**: ユーザ空間スレッドで CPU 例外・フォールトが発生した際に、カーネルがフォールト情報を同期 IPC または非同期通知として送出する宛先。詳細は [ipc_and_sync.md](./ipc_and_sync.md)。

### 実行・スケジューリング

- **TCB (Thread Control Block)**: 実行スレッド（Thread）のコンテキスト（レジスタ状態、CSpace、VSpace、フォールトハンドラ等）と実行状態を保持するカーネルオブジェクト。詳細は [sched_and_execution.md](./sched_and_execution.md)。
- **SchedNode**: CPU 実行権と残り時間（`RemainingTime`）を表すカーネルオブジェクト。ユーザ空間スケジューラによる委譲や呼び出し連鎖の駆動に用いることで、ポリシーとメカニズムを分離した実行制御を実現する。詳細は [sched_and_execution.md](./sched_and_execution.md)。
- **SchedDomain**: 実行権（`SchedNode`）の委譲・実行コンテキストを管理するドメイン単位（Base Domain および IRQ Domain）。詳細は [sched_and_execution.md](./sched_and_execution.md)。

### メモリ・デバイス

- **RamObject**: 連続した物理メモリ領域を管理するカーネルオブジェクト。カーネルオブジェクトや `Frame` を生成（Retype）するための原資となる。詳細は [memory_and_vspace.md](./memory_and_vspace.md)。
- **Retype**: ユーザ所有の `RamObject` から物理メモリを切り出し、指定した型のカーネルオブジェクトまたは `Frame` を明示的に生成する操作。詳細は [memory_and_vspace.md](./memory_and_vspace.md)。
- **Frame**: 仮想アドレス空間（VSpace）や I/O アドレス空間（IOAS）へマップ可能な物理メモリ領域を表す Capability。詳細は [memory_and_vspace.md](./memory_and_vspace.md)。
- **VSpace**: プロセス／スレッドに紐づく仮想アドレス空間の概念。実体は最上位レベルの `PageTableObject` である。詳細は [memory_and_vspace.md](./memory_and_vspace.md)。
- **PageTableObject**: CPU の階層ページテーブルの 1 レベルを表すカーネルオブジェクト。下位テーブルや `Frame` のマッピングを管理する。詳細は [memory_and_vspace.md](./memory_and_vspace.md)。
- **IOPageTableObject**: IOMMU 用の階層 I/O ページテーブルの 1 レベルを表すカーネルオブジェクト。デバイスの DMA アクセス可能範囲を制御する。詳細は [device_and_iommu.md](./device_and_iommu.md)。
- **IOAS (I/O Address Space)**: IOMMU によってデバイスに提供される DMA 用のアドレス空間。最上位レベルの `IOPageTableObject` を `IOMMU Group` にバインドすることで構成される。詳細は [device_and_iommu.md](./device_and_iommu.md)。
- **IOMMU Group**: ハードウェア上の DMA 隔離の最小単位となるデバイス集合。同一グループ内のデバイスは共通の IOAS を共有する。詳細は [device_and_iommu.md](./device_and_iommu.md)。
- **Device**: 特定のハードウェアデバイス（PCI デバイス等）のコンフィグレーションアクセス、BAR マッピング、割り込み設定、リセット等を制御する Capability。詳細は [device_and_iommu.md](./device_and_iommu.md)。
- **DeviceControl**: システム上の IOMMU Group やデバイス構成を列挙し、`IOMMU Group` Capability を生成するためのルート制御 Capability。詳細は [device_and_iommu.md](./device_and_iommu.md)。
- **IRQHandler**: 特定のハードウェア割り込みベクタを管理し、`Notification` へのバインドや割り込み処理の実行時間制御を行う Capability。詳細は [device_and_iommu.md](./device_and_iommu.md)。
