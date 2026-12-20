# IPC・同期・フォールト処理 アーキテクチャ

本書は、OZ OS における同期メッセージパッシングの端点（`Endpoint`）、呼び出し連鎖における `SchedNode` 駆動と切断セマンティクス、非同期通知（`Notification`）、および IPC ベースのフォールト処理モデルを定義する。全体方針と用語定義は [overview.md](./overview.md)、Capability・CDT の詳細は [capability_and_cdt.md](./capability_and_cdt.md)、システムコール体系と転送契約は [abi_and_syscall.md](./abi_and_syscall.md)、`SchedNode`・`TCB` の実行モデルは [sched_and_execution.md](./sched_and_execution.md) を参照のこと。

## 1. Endpoint と同期 IPC

### 1.1 2 種類の Capability と役割分離

`Endpoint` は同期メッセージパッシング（IPC）の通信端点を表すカーネルオブジェクトであり、役割の異なる 2 種類の Capability によって参照される。

- **`RecvEndpoint`（受信・管理側）**: サーバ側が保持する Capability であり、要求の受信（`RECV`）や送信側 Capability の生成（`CREATE_SEND`）などの管理権限を持つ。
- **`SendEndpoint`（送信・呼び出し側）**: クライアント側へ配布される呼び出し専用の Capability であり、呼び出し元を識別するための `Badge` を保持する。`SendEndpoint` の生成・`Badge` 付与および既付与 `Badge` の上書き禁止の原則は [capability_and_cdt.md](./capability_and_cdt.md) に従う。

### 1.2 同期ランデブーと待機キュー

`Endpoint` を介した通信は、送信側と受信側が同期して受け渡しを行うランデブーモデルに基づき、`Call`・`Recv`・`Reply`・`ReplyRecv` の 4 操作で構成する。

- **FIFO 待機キュー**: `Endpoint` は送信（`Call`）待機側と受信（`Recv`）待機側の双方に FIFO キューを持つ。1 つの `RecvEndpoint` に対して複数のワーカースレッドが同時に `Recv` 待機でき、到着した要求と FIFO 順にランデブーする。
- **待機発生時のアンワインド**: `Call` 時に受信待機者が存在しない場合、または `Recv` 時に送信待機者が存在しない場合（`NONBLOCK` 指定時を除く）、対象スレッドは待機状態へ遷移し、駆動元の `SchedNode` は `BLOCKED` 理由を伴って上位の委譲元へアンワインドされる（詳細は [sched_and_execution.md](./sched_and_execution.md) を参照）。

### 1.3 メッセージ転送と受信スロットの予約

IPC におけるメッセージおよび Capability の受け渡しは、固定長ワードのインラインペイロードと任意の 1 つの Capability 添付として直接行う。Capability 転送モード（`NONE` / `COPY` / `COPY_EXT`）や受信スロットの検証・復帰時競合の契約は [abi_and_syscall.md](./abi_and_syscall.md) に従う。

受信待機時に指定された受信先スロットは、待機期間中の整合性を保つための内部的な予約状態（Placeholder）として扱う。

### 1.4 サーバ不在の検知

`Endpoint` は `RecvEndpoint` による参照の有無を追跡する。ある `Endpoint` を指す `RecvEndpoint` がすべて消滅した場合、その `Endpoint` で待機中の全スレッドをキャンセルエラーで解放し、それ以降の `Call` もサーバ不在エラーとして拒否する。

## 2. 呼び出し連鎖（Call Chain）と `SchedNode` 駆動

### 2.1 `SchedNode` 駆動とネストの原則

同期 `Call` がランデブーしてから `Reply`（または `ReplyRecv` の Phase 1）が完了するまでの間、呼び出し元（Caller）と呼び出し先（Callee）の間には**呼び出し連鎖（Call Chain）**が形成される。

- **ルート `SchedNode` による駆動**: 呼び出し連鎖が形成されている間、末端の呼び出し先 `TCB` は、呼び出し連鎖のルートに位置する `TCB`（または `IRQ CallNode`）に紐づく `SchedNode` によって駆動される。
- **任意段数のネスト**: 呼び出し先サーバが要求処理中に別のサーバへ `Call` することで、単一のルートを共有する任意段数のネストした呼び出し連鎖を形成できる。
- **単一未返答の原則**: 1 つの `TCB` が同時に未返答のまま保持できる要求は最大 1 件とする。呼び出し連鎖の末端として応答義務を負っている状態での新規 `Recv` は拒否され、応答には `Reply` または `ReplyRecv` を用いる。

### 2.2 内部 CSlot リンクと切断セマンティクス

呼び出し元（Caller）から呼び出し先（Callee）への呼び出し連鎖リンクは、CDT に参加する**内部 CSlot** として保持する。

- **`CancelIPC` による切断**: 対象 `TCB` に Callee への内部 CSlot が存在する場合、`CancelIPC` はその内部 CSlot を破棄したうえで対象 `TCB` を `Runnable` 状態へ遷移させる。
- **内部 CSlot 破棄時の共通切断処理**: 呼び出し連鎖の内部 CSlot が破棄されると、`CancelIPC` に起因するか親 Capability の `Revoke` に起因するかを問わず、同一のチェーン切断処理が発火する。この切断処理により、Caller 側の解放と `SchedNode` の復帰、および切り離された下流（Callee 側サブチェーン）の独立化が行われる。
- **下流（サーバ）`TCB` の破棄**: 呼び出し連鎖の途中で呼び出し先 `TCB` が破棄された場合、カーネルは上流のクライアントへキャンセルエラーを返して `SchedNode` の駆動権を戻す。上流が `IRQ CallNode` である場合は、割り込みドメインを安全に終了させる（詳細は [sched_and_execution.md](./sched_and_execution.md) を参照）。
- **一時委譲 Capability の自動失効**: `Call` 時の `COPY_EXT`（`COPY_REVOKE`）で一時委譲された Capability は、正常な `Reply` の完了時だけでなく、`CancelIPC` や `TCB` 破棄等による呼び出し連鎖の切断時にも自動的に `Revoke` される。

## 3. Notification

### 3.1 2 種類の Capability と役割分離

`Notification` は、128 ビットのビットマスクによる非同期シグナルの蓄積・待機およびイベント集約を担うカーネルオブジェクトであり、役割の異なる 2 種類の Capability によって参照される。同期 IPC である `Endpoint` とは役割を分離し、割り込みやフォールト通知、`SchedNode` の状態遷移通知などの多対 1 非同期イベント伝達（Doorbell）に用いる。

- **`RecvNotification`（受信・管理側）**: 受信・管理側が保持する Capability であり、シグナルの待機（`Wait`）・非ブロッキング取得（`Poll`）、送信側 Capability の生成・派生（`CreateSendNotification` / `DeriveSendNotification`）、および親への階層バインド管理（`BindParent` / `UnbindParent`）を担う。
- **`SendNotification`（送信・通知先側）**: 送信元や他カーネルオブジェクトの非同期通知先として配布される送信専用の Capability であり、128 ビットのシグナルマスクを保持し、`Signal` 操作によって対象 `Notification` へ非同期シグナルを送出する。マスクの付与および既付与マスクの上書き禁止の原則は [capability_and_cdt.md](./capability_and_cdt.md) の `Badge` 規則に従う。マスク未設定（ゼロ）の `SendNotification` は、`Signal` 実行時や他オブジェクトへのバインド時に 128 ビットマスクを指定して使用できる。
- **通知元からの状態取得モデル**: `SchedNode`、`Endpoint`、`TCB`、`IRQHandler`、`IommuGroup` 等のカーネルオブジェクトへ `SendNotification` をバインドした場合、`Notification` はイベント発生の起床合図を伝達し、具体的なイベント種別や付随情報は各通知元オブジェクトへの直接参照によって取得する。

### 3.2 蓄積・待機・キャンセルと受信側不在の検知

- **128 ビットマスクの蓄積と起床**: `Signal` は 128 ビットのマスクを既存の蓄積ビットへ論理和（OR）で蓄積する。`Wait` で待機中のスレッドが存在する場合は FIFO 先頭の 1 スレッドを起床させ、蓄積されていた全 128 ビットを渡したうえで蓄積状態をクリアする。
- **`Wait` と `Poll`**: `Wait` は蓄積ビットが非ゼロであれば即座に全 128 ビットを取得・クリアして返却し、ゼロであれば対象スレッドを待機状態へ遷移させ、駆動元の `SchedNode` を `BLOCKED` 理由を伴って上位の委譲元へアンワインドする。`Poll` は非ブロッキングで蓄積ビットを取得・クリアする。
- **`CancelIPC` による待機解除**: `Wait` で待機中のスレッドに対して `TCB` の `CancelIPC` を実行すると、対象スレッドは待機キューから外れ、キャンセルエラーを伴って `Runnable` 状態へ復帰する。
- **受信側不在の検知**: `Notification` は `RecvNotification` による参照の有無を追跡する。ある `Notification` を指す `RecvNotification` がすべて消滅した場合、その `Notification` で待機中の全スレッドをキャンセルエラーで解放する。

### 3.3 階層化（Radix-128 通知ツリー）

- **親へのバインド**: `RecvNotification` は `BindParent` により、親となる別の `Notification` を指す `SendNotification` を CDT に参加する内部 CSlot として最大 1 つ保持でき、多段のイベント集約ツリー（Radix-128 階層）を構成できる。`UnbindParent` または親 Capability の `Revoke` により内部 CSlot が解放されると親子リンクが解除される。
- **立ち上がりエッジ伝播とホップ上限**: 待機スレッドが不在の状態で蓄積ビットがゼロから非ゼロへ遷移した際（およびバインド時点で未消費の蓄積ビットが存在し待機スレッドが不在の際）、カーネルは設定されたマスクを用いて親へシグナルを伝播する。親方向への伝播は一定の上限ホップ数の範囲内で反復実行し、1 回の `Signal` によるカーネル処理時間を有界に保つ。
- **子への直接 `Wait`**: 親にバインドされた子 `RecvNotification` に対しても直接 `Wait` を行える。子に待機スレッドが存在する場合は、その待機スレッドが蓄積ビットを優先して消費する。

## 4. IPC ベースのフォールト処理

### 4.1 Fault Endpoint と Fault Notification の 2 層モデル

ユーザ空間スレッドの実行中に発生した CPU 例外（マスク不能な致命的例外を除く）は、ポリシーとメカニズムの分離原則に基づきユーザ空間のハンドラへ委譲する。

- **同期フォールト IPC（`Fault Endpoint`）**: `TCB` ごとに `Fault Endpoint`（`SendEndpoint`）と対象例外マスクを設定できる。マスクに該当する CPU 例外が発生すると、カーネルはフォールト情報を同期 IPC（フォールト IPC）として `Fault Endpoint` へ送出する。
- **非同期フォールト通知（`Fault Notification`）**: `Fault Endpoint` が未設定である場合、発生した例外が対象マスク外である場合、またはフォールト IPC が中断された場合、カーネルは対象 `TCB` をフォールト停止状態へ遷移させ、設定されていれば `Fault Notification` へ非同期通知を送る。
- **システムコールエラーとの境界**: システムコールの引数不正や Capability 権限不足などはフォールト IPC の対象とせず、同期エラーコードとして呼び出し元へ直接返却する（[overview.md](./overview.md) を参照）。

### 4.2 フォールト IPC の伝達・駆動・コンテキスト保護

- **ハンドラへの伝達情報**: フォールト発生時、カーネルは `Fault Endpoint` に設定された `Badge` と、例外種別・フォールトアドレス・命令位置等の例外情報をインラインペイロードとして、通常の `Recv` と同一の形式でハンドラへ届ける。
- **`SchedNode` による駆動**: フォールト IPC も通常の同期 `Call` と同一の呼び出し連鎖を形成する。したがって、フォールトハンドラはフォールト元スレッドの呼び出し連鎖ルートに紐づく `SchedNode` によって駆動される。
- **コンテキスト保護と再開**: フォールト IPC の呼び出し連鎖中、フォールトした `TCB` のユーザ実行コンテキストは保護される。ハンドラが `Reply`（または `ReplyRecv`）で応答すると、対象 `TCB` のレジスタ状態を損なうことなく元の実行位置から処理を再開する。フォールトしたスレッドは受信スロットを指定しないため、ハンドラが `Reply` に Capability を添付した場合でも受け取られないだけであり、再開動作を妨げない。

### 4.3 フォールト停止状態からの制御

フォールト停止状態にあるスレッドの再開や実行コンテキストの変更（命令位置やスタックポインタの書き換え等）は、対象 `TCB` への明示的な操作によって行う。また、スレッドを終了させる場合は、Capability の破棄に伴う `TCB` オブジェクトの破棄として表現する。
