# lpr_supervisor — セッションごとの Linux 実行環境

<a id="job-graph"></a>
## Job 関係グラフ

実線は Job の親子関係と Task の所属、点線は管理 FD による操作を示す。各セッションの PID 1 が直接作った子も同じ Workload に入る。

```mermaid
flowchart TB
    R[Root Job] --> M([root])
    R --> P[Sessions Job]
    M -. 障害時の回収 .-> P
    P --> D([sessiond])
    P --> A[Session Job A]
    P --> B[Session Job B]
    D -. 一括終了 .-> A
    D -. 一括終了 .-> B
    A --> SA([lpr_supervisor A])
    A --> WA[Workload Job A]
    B --> SB([lpr_supervisor B])
    B --> WB[Workload Job B]
    SA -. 起動・終了監視 .-> WA
    SB -. 起動・終了監視 .-> WB
    WA --> IA([PID 1])
    WA --> CA([未登録の子 A])
    WB --> IB([PID 1])
    WB --> CB([未登録の子 B])
    classDef job fill:#daecff,stroke:#276494,color:#143859
    class R,P,A,B,WA,WB job
```

### 現在の起動経路

[sessiond](sessiond.md) が管理 IPC の要求に応じてセッションを生成する。[起動プロファイル](../userland/sessiond/tests/profiles.toml)に初期 ELF と Supervisor・Workload それぞれの上限を指定する。

| 保持者 | 対象 | 配布する権限 |
|---|---|---|
| sessiond | Session Job | USE、DELEGATE、CONTROL、WAIT、INSPECT、TRANSFER |
| Supervisor | FD 5 の Workload Job | USE、CONTROL、WAIT、INSPECT |
| Supervisor | FD 6 の Workload Factory | USE |
| PID 1 | FD 3 の自己 Task | MAP、SPAWN、EXEC、INSPECT、SIGNAL |

[Supervisor](../userland/lpr_supervisor/src/session.c) は起動時に読み取り専用で渡された静的 ELF を Workload にロードし、元の写像を解放する。PID 1 は標準入出力、自己 Task、準備通知だけを受け取る。管理 FD の配布は [sessiond](../userland/sessiond/src/launch.c) が行う。

PID 1 が終了すると Supervisor は Workload に終了を要求し、購読していた EXITED を受けて終了結果を返す。Supervisor 自身の停止や起動失敗では sessiond が Session 全体を回収する。sessiond が消失した場合は root が Sessions Job を終了する。再試行は新しい Job と Factory を使う。

`python3 -B userland/lpr_supervisor/tests/boot.py` は、二つのセッション、未登録の子、片側だけの終了、予算不足時の再試行とページ返却を QEMU で検査する。

以降は Linux 実行環境全体の契約を示す。現在の初期プログラムには native ELF を使う。Linux ELF ローダーと既存 LPR のプロセス管理 RPC はこの起動経路に未接続。

**一つのログインに一つの Session Factory と一つの lpr_supervisor を割り当てる。** 同じユーザーがデスクトップと SSH に同時ログインした場合も、別々の Supervisor がそれぞれ PID 1 を起動する。片方のログアウトで、もう片方のプロセスや予算には触れない。

## 1. 所有関係

```text
Root Factory
├── System Factory
│   ├── sessiond
│   ├── FileD
│   └── logd
├── Driver Factory
│   └── kobox2 など
└── Sessions Factory
    ├── Session A Factory                         デスクトップ
    │   ├── Supervisor Factory A
    │   │   └── lpr_supervisor A
    │   └── Workload Factory A
    │       ├── PID 1  セッション初期プロセス
    │       ├── PID 2  Xfce
    │       └── PID 3  ブラウザ
    └── Session B Factory                         SSH
        ├── Supervisor Factory B
        │   └── lpr_supervisor B
        └── Workload Factory B
            ├── PID 1  シェル
            └── PID 2  エディタ
```

この木は資源の課金先を示す。Linux の親子関係は各 Supervisor 内のプロセス表に持つ。たとえば A のブラウザが子を十個作っても Factory の木は変わらない。親が終了して子が PID 1 に引き取られても、課金先は Workload A のままになる。

| 主体 | 所有する状態 | 操作 |
|---|---|---|
| [root](root-service.md) | システム起動構成、全体の予算 | Sessions Factory を作成し、sessiond に DELEGATE を渡す |
| sessiond | ログインとセッションの対応、Factory と Job の管理 FD、Supervisor の Task FD | 予算とサービス権限を配り、終了と最終回収を確認する |
| lpr_supervisor | 自セッションの PID 表、資格情報、親子関係、待機者、プロセスグループ、終了結果 | プロセス操作を仲介し、Linux の観測結果を確定する |
| 各 Linux Task 内の LPR | 呼出スレッドの実行文脈、Linux FD 表、アドレス空間の管理情報 | Linux syscall を処理し、プロセス間の調停が必要な操作を Supervisor に依頼する |
| FileD などの提供側 | 登録したクライアント、サービス固有の資源 | 委譲した端点ごとに要求を受け、接続終了時に参照を回収する |

sessiond はセッション単位で [Session Job と Workload Job](kernel/job.md) を保持する。Supervisor は Session Job 直下、Linux Task は Workload Job 以下に所属する。個々の Linux Task の監視、PID 検索、wait は Supervisor 内で完結する。

## 2. Session Factory の予算

[Factory の仕様](kernel/factory.md) と [公開型](../abi/include/pacha/factory.h) の `bytes` を K、`pages` を U と表記する。K はカーネル管理用のバイト数、U はユーザーメモリのページ数。上限をそれぞれ独立に扱う。

| 課金先 | 主な消費 |
|---|---|
| Session | 子 Factory 本体の管理費と、二つの子に委譲した予算 |
| Supervisor | Supervisor 自身の Task、Thread、FD 表、購読、PID 表や待機記録を置くメモリ |
| Workload | 全 Linux Task と Thread、各 FD 表、私有ページ、COW で新たに確保するページ |
| System 側の管理者 | 自身の FD 表、セッション台帳、非常停止用の参照を保持する費用 |

各枠で `used + pending + delegated <= limit` を守る。子の上限全額が親の delegated に入る。子の used を親に再加算しない。二つの子に親の K 全額を振り分けると、子 Factory 本体の費用が足りなくなる。起動時にこの費用を残し、途中で derive に失敗したら生成済みの子から逆順に解放する。

たとえば U 上限が 262,144 ページのセッションで、Supervisor に 8,192 ページを予約すると、Workload に配れるのは最大 253,952 ページになる。4 KiB ページなら管理側 32 MiB、実行側 992 MiB。これは計算例で、固定の配分値は設けない。Supervisor の未使用分は Workload に貸し出さない。

### 確保時の規則

- root は全セッション分の委譲枠を sessiond に渡す。sessiond はそこから個別の Session を作成し、さらに Supervisor と Workload を derive する。Root Factory の管理 FD は渡さない。
- sessiond は Supervisor の Task、初期 Thread、起動用メモリを作るときに Supervisor Factory を明示する。Supervisor は PID 1 の生成時に Workload Factory を明示する。作成者の既定値を使うと親側に課金される資源を起動コードで洗い出す。
- Linux Task にとっての既定 Factory は Workload。通常の確保と fork は `factory = -1` を使う。プロセス数に比例した予算分割は行わない。
- FD の転送で既存オブジェクトの課金先は変わらない。転送先の FD 表拡張は転送先の負担。FileD が作った窓や kobox2 が供給するページには提供側の費用が残り得る。提供側にも接続数、未処理要求、保持メモリの上限を設ける。
- sessiond の管理用 FD 数はセッション数に比例する。各 Supervisor はプロセス表と監視用 FD に必要な予算を生成時に確認する。
- Factory で制御するのは K と U。CPU 時間、ディスク容量、通信量は個別の資源管理に従う。

### 予算を使い切った場合

Workload が上限に達したら、新しい Task やページを必要とする操作だけを失敗させる。Supervisor は残ったプロセスの終了、wait、資格情報の整理を続ける。Supervisor 側の記録枠が不足した場合は、子を実行可能にする前に生成を拒否する。終了処理用の記録と監視枠は登録時に確保しておく。停止に必要な新規ページを Workload に要求しない。

## 3. Capability の配布

| 保持者 | 対象 | 権限と用途 |
|---|---|---|
| sessiond | Session Factory | DELEGATE、REVOKE。二つの子を作り、最後に失効させる |
| sessiond | Supervisor / Workload Factory | USE。Workload の USE を渡す元 FD に TRANSFER を持たせる |
| sessiond | Session Job と Workload Job | USE、CONTROL、WAIT、INSPECT、TRANSFER。Session Job には DELEGATE も付ける |
| sessiond | Supervisor Task | CONTROL、WAIT、INSPECT。異常終了を監視する |
| Supervisor | Workload Job | USE、CONTROL、WAIT、INSPECT。アプリ別に子 Job を発行する構成では DELEGATE と発行対象の権限も与える |
| Supervisor | 自己 Task | MAP、SPAWN、INSPECT。初期プロセスの作成と起動に使う |
| Supervisor | Workload Factory | USE のみ。初期 Task とその起動資源を確保する |
| Supervisor | 管理する Linux Task | CONTROL、WAIT、INSPECT、SIGNAL。構築時の MAP、SPAWN は必要な期間だけ保持する |
| Linux プロセス | 自己 Task | MAP、SPAWN、EXEC、INSPECT、SIGNAL |
| Linux プロセス | Supervisor、FileD | プロセス専用の呼出端。受付端や管理端は渡さない |
| Linux プロセス | Factory | 既定参照のみ。Factory FD は初期 FD 表に含めない |

自己 Task FD と親が受け取る子 Task FD は別々に権限を指定する。初期 FD 列は許可リストから作る。監督用 FD は Linux アプリケーションの FD 表に載せず、起動準備中に一時的に受け取る FD は継承禁止にする。

### サービスの分離

サービスの提供者が同一でも、セッションごとに異なる端点を配る。

| 例 | デスクトップ A | SSH B |
|---|---|---|
| Supervisor | A のプロセス専用端点 | B のプロセス専用端点 |
| ファイル | A の登録権限から発行 | B の登録権限から発行 |
| 端末 | GUI 用端末 | SSH 用疑似端末 |
| GPU、入力、音声 | ログイン先の許可に従う | 既定では配布しない |
| ネットワーク | A のポリシー | B のポリシー |

[FileD](../userland/filed/README.md) の現在の管理端には実行用 open や資格情報変更の権限がある。管理端の複製を各 Supervisor に配ると、他セッションの登録に触れられる。最初は管理端を持つ信頼済みの起動側が発行を仲介し、Supervisor には自セッションの対象だけを指定できる窓口を渡す。FileD に登録するクライアント ID と Linux PID の対応はセッションごとに保持する。

同じ UID や同じパスのファイルを意図して共有する場合もある。別々の端点だけではファイルツリー、ネットワーク、デバイス内部の状態は分離されない。名前空間やアクセス範囲は提供側の機能と配布ポリシーで決める。セッション間で明示的に転送した FD の寿命も追跡対象になる。

## 4. セッションの状態と起動

```mermaid
stateDiagram-v2
    [*] --> Allocating
    Allocating --> Starting: 二つの子を確保
    Starting --> Running: Supervisor と PID 1 が起動
    Allocating --> Draining: 確保失敗
    Starting --> Draining: 起動失敗
    Running --> Stopping: logout または PID 1 終了
    Running --> Draining: Supervisor 消失
    Stopping --> Draining: 終了合意または期限到達
    Draining --> Retained: 残存参照あり
    Retained --> Draining: 参照の返却を確認
    Draining --> Closed: 予算返却を確認
    Closed --> [*]
```

1. sessiond は認証済みの主体、起動対象、サービスの許可リスト、K/U 上限を受け取る。ログインごとにセッション識別子を発行する。UID は識別子の代わりに使わない。
2. Session Factory から二つの子 Factory を作る。sessiond は自分の所属 Job の下に Session Job、その下に Workload Job を作り、終了監視を用意する。
3. Supervisor Factory に課金して Session Job 直下に Supervisor を起動する。初期 FD には自己 Task、sessiond との専用端点、Workload Factory と Workload Job の USE、許可したサービスの窓口を入れる。
4. Supervisor は PID 表と永続購読を用意し、管理要求を受けられることを通知する。sessiond は初期プログラム、引数、環境、資格情報と標準入出力を渡す。
5. Supervisor は Workload Factory と Workload Job を明示して PID 1 の Task を作り、実行イメージと初期 Thread を準備する。Supervisor が終了を購読してから Thread を開始する。
6. PID 1 の起動確定をもって Running を通知する。起動途中の切断や期限切れは、公開済みの FD と起動済み Task を記録に従って回収する。

同じセッション識別子のまま Supervisor だけを再起動しない。プロセス表を失った場合は元のセッションを回収し、新しいログインとして作り直す。

## 5. Supervisor 内の状態

一つの Supervisor が一つのプロセス表を更新する。通常の要求、Task の終了、期限、sessiond の停止要求を一つの Subscription で受け取る。ファイル読み込みや他サービスからの応答待ちでこのループを止めない。長い処理は完了通知と操作記録を使って再開する。

| 記録 | 内容 | 解放条件 |
|---|---|---|
| セッション | sessiond との端点、Workload FD、起動ポリシー、受付状態 | 全登録と未完了要求の整理後 |
| プロセス | PID、再利用を識別する世代、親、PGID、SID、資格情報、Task FD、サービス登録 | 終了結果の消費または自動回収後 |
| スレッド | TID、所属プロセス、スレッド宛て配送に必要な参照 | スレッド終了時 |
| 待機 | 呼出元、対象条件、返信権、取消状態 | 返信、取消、呼出元終了のいずれか一度 |
| 生成途中の子 | 予約 PID、親、操作識別子、取得済み FD、開始状態 | プロセス表への移行または取消時 |

Linux の `setsid()` はこの表の SID とプロセスグループを変更する。ログインに対応する Session Factory と Supervisor の選択は変わらない。

```mermaid
stateDiagram-v2
    [*] --> Reserved: PID と監視枠を予約
    Reserved --> Prepared: Task と終了用 FD を登録
    Prepared --> Live: 初期 Thread を開始
    Reserved --> Cancelled: fork 失敗
    Prepared --> Cancelled: 開始前に取消
    Live --> Live: exec 成功
    Live --> Stopped: 停止
    Stopped --> Live: 再開
    Live --> Zombie: Task 終了を確認
    Stopped --> Zombie: Task 終了を確認
    Zombie --> Reaped: wait または自動回収
    Cancelled --> [*]
    Reaped --> [*]
```

PID はセッション内でのみ一意。遅延した通知の照合には PID と登録世代を使う。送信元は受信端点の登録から確定する。別セッションに同じ番号の PID がいても、検索、kill、wait の探索先を広げない。

### fork と clone

1. 親の LPR が生成を要求する。Supervisor は親の生存、受付状態、登録上限を確認し、PID と操作記録を予約する。
2. `task.clone` は自己 Task に対する操作なので親 Task が呼ぶ。既定の Workload を選ぶ。生成直後の子には Thread がない。
3. 親は子 Task の監視と終了に必要な権限を Supervisor に渡す。子が継承した親専用のサービス端点を子専用の端点に入れ替える手順を、子の初期化経路に含める。
4. 開始権を持つ側が初期 Thread を一度だけ開始する。開始直後に終了しても記録が残るよう、終了監視を先に登録する。開始に失敗したら PID とサービス登録を取り消す。
5. 親に子 PID、子に 0 を返す。開始後に親の返信先が消失した場合は実行中の子を孤児として扱い、再送で二重に起動しない。

同じアドレス空間を共有する Linux Thread の生成は既存 Task への Thread 追加として扱う。PID 名前空間と Workload は共通になる。各 clone フラグの受け入れ条件は LPR と合わせて実装する。

### exec

自己 Task の EXEC を使う。LPR が同じ Workload Factory と所属 Job に準備用 Task を作り、イメージと初期文脈を検査してから `task.replace` を呼ぶ。PID、親、所属グループ、既定 Factory は維持する。成功時には旧文脈に復帰しないので、新しいイメージの起動経路から完了を通知する。失敗時は準備用参照を返し、元のプログラムを継続する。交換後に起動通知が来ず終了した場合は Task の終了結果を優先する。

### wait、終了、シグナル

- Task の WAIT で終了を検出し、INSPECT で結果を取得する。終了理由と CPU 時間を保存し、Task FD は早期に閉じる。Zombie は Linux の待機に必要な記録だけを持つ。
- 待機対象に一致する親へ結果を一度だけ渡す。待機者が消えたときは未配送の結果を残す。子がなく待てない場合と、子が実行中で WNOHANG を指定された場合を区別する。
- 通常の親が終了した場合は生存する子をセッション内の PID 1 に引き取らせる。PID 1 の終了はセッション停止の契機とする。
- シグナルは自セッションの PID、TID、プロセスグループから対象を絞り、資格情報と Linux の配送条件を確認する。Task への通知と強制終了の CONTROL は別々に扱う。

## 6. 停止、障害、残存参照

通常停止では次の順序を使う。

1. sessiond は Stopping に移り、新規のプロセス登録とサービス発行を閉じる。Supervisor は未開始の子を取り消し、実行中のプロセスに終了を要求する。
2. 猶予期間中は終了処理に必要な確保を許す。期限到達または通常終了の確認後に Workload を revoke する。緊急停止では猶予を設けない。
3. sessiond が Workload Job を terminate し、EXITED を待つ。Supervisor は個別の終了結果を整理する。Supervisor の消失や期限超過時は Session Job 全体を terminate する。
4. サービス登録を解除し、Session Job の終了を確認する。Job FD を閉じ、Supervisor Factory を revoke し、子の管理 FD を整理する。最後に Session の新規利用を止める。
5. 予算の返却を確認して Closed に移す。外部に渡した FD や残存写像が資源を保持している間は Retained として課金元と残額を記録する。子の管理 FD 自体が回収を妨げないよう、解放後は親の delegated と台帳を照合する。

[Job ABI](kernel/kernel-structure.md#job-abi) による一括終了は、Supervisor への登録前に作成された Task にも適用される。

Job の終了と Factory の予算返却は別々に報告する。Job の終了後も外部参照による残額があれば Retained とする。

## 7. 起動経路の実装

- [sessiond の起動処理](../userland/sessiond/src/launch.c) がセッション別の Job と Factory を用意する。
- [起動契約](../userland/lpr_supervisor/include/lpr_supervisor/session.h) が管理 FD の番号と初期 ELF の配置先を定める。
- [Supervisor](../userland/lpr_supervisor/src/session.c) は PID 1 の起動と準備通知、Workload の終了を監視する。
- [libcapsule](../userland/libcapsule/native/capsule.c) は指定された Job に Task を所属させ、Task、初期 Thread、ロード用メモリに指定された Factory を使う。

## 8. 検証と運用

記録にはセッション識別子、PID と世代、操作、対象 Factory、結果を含める。資源不足時は K/U のどちらが不足したか、limit、used、pending、delegated を残す。通常の I/O ごとに管理ログを出さない。

| 試験 | 成功条件 |
|---|---|
| 同一 UID で二つのセッションを起動 | 両方の PID 1 が動き、A から B の PID のみを指定して操作できない |
| A だけにデバイス端点を委譲 | B の初期 FD と fork 後の FD にその端点が現れない |
| A の Workload で K と U を別々に使い切る | A の Supervisor が終了と wait を処理し、B で新しいプロセスを起動できる |
| Supervisor の管理枠不足 | 未開始の子、仮 PID、余分なサービス登録を残さない |
| fork 予約中、監視登録直後、開始直後に親を終了 | 二重起動、PID の誤再利用、終了結果の消失がない |
| exec 成功と失敗 | どちらでも PID と課金先を維持し、失敗時には元の空間を保持する |
| Supervisor を強制終了 | sessiond が Session Job を終了し、B は継続する |
| 他セッションに FD を渡してからログアウト | 課金先を保持し、最後の参照の返却後に予算が戻る |
| PID 登録前に親が終了 | 作成済みの子も Workload Job の終了対象に含まれる |
| 起動失敗とログアウトを反復 | Session の委譲額、管理 FD、監視登録数が開始前に戻る |
