# 実行制御・SchedNode・TCB アーキテクチャ

本書は、OZ OS における実行権の抽象化（`SchedNode`）、実行ドメイン階層（`SchedDomain`）、スレッド管理（`TCB`）、Per-CPU 単一カーネルスタックに基づく統一ディスパッチ／アンワインド、およびカーネル `Scheduler` の責務境界を定義する。全体方針と用語定義は [overview.md](./overview.md)、Capability・CDT の詳細は [capability_and_cdt.md](./capability_and_cdt.md)、システムコール体系は [abi_and_syscall.md](./abi_and_syscall.md) を参照のこと。

## 1. SchedNode（実行権と時間制御）

### 1.1 概念と時間モデル

`SchedNode` は、CPU 実行権と残り時間（`RemainingTime`）を表すカーネルオブジェクトである。

- **ルート `SchedNode`**: 起動時に初期プロセス（Root Server）へ付与されるルート `SchedNode` は、無限の `RemainingTime` を持つ。
- **`Switch` による時間設定**: `Switch` 操作で委譲先 `SchedNode` へ `TimeLimit` を指定することにより、委譲先の `RemainingTime` を設定して実行権を委譲する。`TimeLimit` には委譲元の `RemainingTime` を超える値も指定できる。`TimeLimit` に `0` を指定した場合は、委譲先の既存の `RemainingTime` を維持したまま再開する。
- **同時減算とタイムアウト**: 実行中は、委譲チェーン上に連なるすべての `SchedNode` の `RemainingTime` が同時に減算され、最初に `0` に達した `SchedNode` がタイムアウトする。

### 1.2 状態モデルと凍結サブチェーン

`SchedNode` は以下の 3 つの状態をとる。

- **`WAIT_START`（非アクティブ）**: アクティブな `SchedDomain` に属していない状態。
  - 単体の `SchedNode` として待機している場合は、`Switch` により自身に紐づく TCB を実行する。
  - 配下に別の `SchedNode` へのリンクを保持している場合は、**凍結サブチェーンのルート**として振る舞い、再度 `Switch` されることで配下の末端から実行を再開する。委譲チェーンの中間にある `SchedNode` が先にタイムアウトして切り離された場合も、配下の委譲チェーンは凍結サブチェーンとして保持される。
- **`RUNNING`**: アクティブな `SchedDomain` の末端として現在実行中の状態。
- **`WAIT_RETURN`**: アクティブな `SchedDomain` 内で下位の `SchedNode` へ実行を委譲し、返却を待っている状態。

### 1.3 `Switch` 操作と内部リンク

`Switch` は、委譲元 `SchedNode`（`A`）に対する操作として委譲先 `SchedNode`（`B`）と `TimeLimit` を指定し、`A → B` の委譲リンクを構築する（`A_cap.Switch(B_cap, TimeLimit)`）。

- **内部 CSlot リンクの方向**: 委譲リンクはルート側から末端側（`A → B`）の方向で CDT 参加型の内部 CSlot として保持する。
- **戻り値の即時確定**: `Switch` 操作自体のシステムコール戻り値は呼び出し時点で即座に確定し、リンク構築の成否を返す。
- **実行中・非実行中双方への適用**:
  - `A` が `RUNNING` であれば、リンク構築後の統一ディスパッチによって即座に `B`（または `B` の凍結サブチェーン末端）へ実行が切り替わる。
  - `A` が `WAIT_START` かつ配下リンクを持たない場合は、実行中でなくとも事前に `A → B` の委譲リンクを構築できる。
- **重複委譲・循環の拒否**: `A` がすでに別の `SchedNode` へ委譲中である場合、または委譲チェーンが循環する場合はエラーを返す。

### 1.4 非同期通知と状態照会

各 `SchedNode` には `Notification` をバインドでき、スケジューリングに関するイベントを管理者（ユーザ空間スケジューラ）へ非同期に通知する（Doorbell 通知）。

- **ディスパッチ可能遷移の通知**: `SchedNode` がディスパッチ不能な状態からディスパッチ可能状態（`Ready`）へ遷移した際（およびバインド時点で既に `Ready` である場合）に通知を送る。
- **アンワインド／切断の通知**: 委譲先から委譲元（`A`）へアンワインドまたはリンク切断が発生した際に、`A` にバインドされた `Notification` へ非同期通知を送る。
- **ステートレスな現在状態照会（Pull）**: `SchedNode` 自体は過去の停止・アンワインド理由といったエッジ履歴を保持しない。管理者は通知契機で対象 `SchedNode` の現在状態を `GetState` により冪等に照会し（`state` / `dispatch_state` / `remaining_us` / `has_callee` / `has_tcb`、または Capability 失効エラー）、以下の 4 理由を識別する。
  - **`TIMEOUT`**: 対象 `SchedNode` の `RemainingTime` が `0` に達している。
  - **`BLOCKED`**: `has_tcb` が真かつディスパッチ不能（IPC 待機やフォールト停止等）になっている。
  - **`ORPHANED`**: `has_tcb` および `has_callee` がともに偽（TCB が紐づいていない、または喪失した）。
  - **`REVOKED`**: 委譲先 `SchedNode` への Capability が `Revoke` 等により失効・削除された。

### 1.5 中間 `SchedNode` の失効・破棄時のアンワインド

委譲チェーン `A → B → C` の実行中に中間ノード `B` が `Revoke` された場合、以下の順序で安全にアンワインドされる。

1. `A` が保持する `B` への内部 CSlot が CDT 経由で破棄され、リンク解除処理が発火する。
2. 末端の実行を停止したうえで `A` と `B` のリンクを解除し、`A` へ `REVOKED` を伴ってアンワインドする。
3. そのまま `B` への参照がすべて失われて `B` 自体が破棄される場合、`B` が保持する `C` への内部 CSlot が解放され、`B` と `C` のリンクが解除されて `C` は `WAIT_START` に戻る（`C` の先にさらに配下リンクが存在する場合は、そのまま凍結サブチェーンを維持する）。`B` に他の参照が残って生存する場合は、`B → C` が凍結サブチェーン（`WAIT_START`）として残る。

## 2. SchedDomain（実行ドメインと割り込み・SMP）

### 2.1 Per-CPU LIFO スタックと 2 種類のドメイン

各 CPU コアは独立した `SchedDomain` の LIFO スタックを持ち、以下の 2 種類のドメインで構成される。

- **Base Domain**: 通常実行を担う基底ドメイン。ルート `SchedNode` を頂点とする。
- **IRQ Domain**: ハードウェア割り込み発生時に現在のドメインの上へ積まれる割り込み実行ドメイン。割り込み処理中に別の割り込みが発生した場合は、IRQ Domain の上へさらに IRQ Domain を積む多段ネストを許容する。

SMP 環境では、各 CPU コアが自身の `SchedDomain` スタック上で独立してディスパッチおよびアンワインドを行う。一方、同一の `SchedNode` や `TCB` が複数コアで同時に実行されることを防ぐため、カーネルの排他制御によって実行を単一コアへ直列化する。

### 2.2 IRQ Domain の駆動と終了手順

割り込み処理は、`IRQHandler` にバインドされた `Notification` への非同期通知と、`IRQHandler` 内の仮想ルート `SchedNode`（`IRQ SchedNode`）から登録済みユーザ `SchedNode` への一時委譲によって駆動される（`IRQHandler` の設定・マスキング・デバイス管理の詳細は [device_and_iommu.md](./device_and_iommu.md) を参照）。

- **起動と 2 段の時間制限**: ハードウェア割り込み発生時、カーネルは対象割り込みをマスクしたうえでバインド済みの `Notification` へ非同期シグナルを送出する。さらに `IRQ SchedNode` に累積 `RemainingTime` が残っており、登録済み `SchedNode`（`S`）が `WAIT_START` かつディスパッチ可能（`Ready`）である場合に限り、現在ドメインの上に IRQ Domain を積んで `IRQ SchedNode → S` の一時委譲リンクを構築し、`S`（凍結サブチェーンであればその末端）へ即座にディスパッチする。このとき `S` には累積 `RemainingTime` と 1 回あたり上限の小さい方を `TimeLimit` として設定し、デカルト木の同時減算により 1 回上限と累積予算の 2 段で実行時間を制御する。
- **共有とフォールバック**: 同一の `SchedNode` を Base Domain や複数の `IRQHandler` と共有できる。割り込み発生時に `S` が未登録であるか既に他ドメインで実行中である場合、または累積 `RemainingTime` が枯渇している場合は、`Notification` へのシグナル蓄積のみを行い、通常のスケジューリングへ委ねる。
- **終了とアンワインド**: `S`（またはその配下）が `Notification` 待機による `BLOCKED`、1 回上限や累積予算の `TIMEOUT`、`ORPHANED`、あるいは登録解除・失効により `IRQ SchedNode` までアンワインドされると、一時委譲リンクを解除して IRQ Domain を 1 段巻き戻し、下位ドメインへ復帰する。
  1. **1 回上限超過（`S` の `TIMEOUT`）**: `S` を `WAIT_START`（配下に子チェーンがあれば凍結サブチェーンルート）へ戻し、ディスパッチ可能（`Ready`）であれば `S` にバインドされた `Notification` へ通知することで、Base Domain 側のユーザ空間スケジューラが通常優先度で残り処理を引き継げるようにする。
  2. **累積予算枯渇（`IRQ SchedNode` の `RemainingTime == 0`）**: `S` 側で委譲チェーンを分断・保持したうえで IRQ Domain を巻き戻し、`IRQ SchedNode` にバインドされた枯渇通知先 `Notification` へ通知する。

### 2.3 アイドルループ

Base Domain に実行可能な `SchedNode` が存在しない場合、カーネルはワンショットタイマーを停止し、割り込みを許可したアイドルループへ遷移して外部割り込みまたはルート `SchedNode` の再実行可能化を待つ。

## 3. TCB（Thread Control Block）

### 3.1 構成要素と状態モデル

`TCB` は、ユーザ空間スレッドの実行主体を表すカーネルオブジェクトであり、以下の要素を保持する。

- ユーザ実行コンテキスト一式（汎用レジスタ、TLS ベース、浮動小数点／SIMD 状態等）
- CSpace ルート（`CNode`）
- VSpace（ルート `PageTableObject`）
- フォールトハンドラ（Fault Endpoint / Fault Notification）
- 所有 `SchedNode` のバインド

これらの内部バインドは CDT に参加し、親 Capability の失効に連動して解除される（詳細は [capability_and_cdt.md](./capability_and_cdt.md) を参照）。

TCB の状態は、実行可能（`Runnable`）と各種の待機・停止状態（IPC 待機、同期待機、フォールト停止等）で構成される。スレッドの実行開始・停止は `SchedNode` による実行権の制御によって表現し、スレッドの終了は Capability 破棄に伴う TCB オブジェクトの破棄として表現する。

### 3.2 所有 `SchedNode` の動的付け替え

TCB にバインドされた `SchedNode` は、ルートか否かや実行中・委譲中かに関わらず、別の TCB へ動的に付け替えることができる。`Switch` 操作の戻り値は呼び出し時点で確定済みであるため、委譲中（`WAIT_RETURN`）の `SchedNode` を付け替えても付け替え先 TCB のレジスタ状態は損なわれず、統一ディスパッチ解決を通じて新しい TCB の実行へ切り替わる。

### 3.3 IPC 呼び出し連鎖における駆動原則

同期 IPC の `Call` により呼び出し連鎖（Call Chain）が形成されている間（サーバが `Recv` してから `Reply` するまでの間）、呼び出し先の TCB は呼び出し連鎖のルートに位置する TCB に紐づく `SchedNode` によって駆動される。TCB の破棄や `CancelIPC` が行われた場合は呼び出し連鎖を安全に切断し、必要なアンワインドを行う（Endpoint や IPC の詳細は [ipc_and_sync.md](./ipc_and_sync.md) を参照）。

## 4. Per-CPU 単一カーネルスタックと統一ディスパッチ／アンワインド

[overview.md](./overview.md) の非プリエンプティブ原則に基づき、各 CPU コアは 1 本の専用カーネルスタックのみを保持する。

- **トラップ入口と非プリエンプティブ完走**: システムコール、CPU 例外、ハードウェア割り込みのいずれも、ユーザ実行コンテキストを対象 TCB へ直接保存し、Per-CPU カーネルスタック上で割り込み禁止のまま処理を完走させる（マスク不能な致命的例外・割り込みの専用スタック処理は [overview.md](./overview.md) を参照）。
- **単一出口（統一ディスパッチ／アンワインド）**: すべてのカーネル処理は単一のディスパッチ解決フェーズを出口とする。
  1. 現在の `SchedDomain` の末端 `SchedNode` に実行可能な TCB が紐づいている場合、カーネルスタックを破棄してその TCB のユーザ実行コンテキストへ復帰する。
  2. 末端が実行不能である場合、有効な上位 `SchedNode` に到達するまで委譲チェーンをアンワインドする。
  3. 現在の `SchedDomain` が空になった場合、IRQ Domain であれば下位ドメインへ復帰し、Base Domain であればアイドルループへ遷移する。

## 5. カーネル Scheduler の責務境界

ポリシーとメカニズムの分離原則に基づき、「次にどのスレッドをどれだけ実行するか」というスケジューリングポリシーはすべてユーザ空間（Root Server および階層化されたユーザ空間スケジューラ）が `SchedNode` の委譲によって担う。

カーネル `Scheduler` は、以下の純粋なメカニズムに専念する。

1. Per-CPU `SchedDomain` スタックの管理
2. アクティブな `SchedNode` 委譲チェーン上の最短 `RemainingTime` に基づくワンショットタイマー制御
3. 実行時間の計測と、アクティブチェーン上の全 `SchedNode` に対する `RemainingTime` の減算
4. 時間切れ・ブロック・オブジェクト破棄・リンク失効に伴うアンワインドおよび `Notification` による非同期通知
