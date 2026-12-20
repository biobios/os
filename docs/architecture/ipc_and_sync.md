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

`Notification` は、ビットマスクによる非同期シグナルの蓄積と待機を担う同期プリミティブである。同期 IPC である `Endpoint` とは役割を分離し、割り込みやフォールト通知、`SchedNode` の状態遷移通知などの非同期イベント伝達に用いる。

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
