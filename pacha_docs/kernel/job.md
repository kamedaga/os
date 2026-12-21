# Job — Task の所属と一括終了

**Job は、一緒に終了させたい Task を束ねるカーネルオブジェクトである。** Task は生成時に一つの Job に所属し、生存中は移動しない。Job は親を一つ持ち、終了要求は子孫へ伝わる。課金先の [Factory](factory.md) は独立に選択する。

[公開 ABI](../../abi/include/pacha/calls.def) の入口 4。操作ごとの権限は [ABI 一覧](kernel-structure.md#job-abi)、セッションの実例は [Job 関係グラフ](../lpr-supervisor.md#job-graph) を参照。

## 1. 使用例と責務

```text
実行の所属                                 資源の課金先

Root Job                                  Session Factory
└── Sessions Job                          ├── Supervisor Factory
    ├── sessiond                          │   └── lpr_supervisor
    └── Session Job                       └── Workload Factory
        ├── lpr_supervisor                    ├── shell
        └── Workload Job                      ├── browser
            ├── shell                         ├── renderer
            ├── Browser Job                   └── editor
            │   ├── browser
            │   └── renderer
            └── editor
```

sessiond は System Factory に課金する。図の右側はその管理下の一セッション分を示す。ブラウザとエディタは Workload の残額を共有する。Browser Job の作成に必要な K だけを確保し、ブラウザ用のページ予算を前もって切り出す必要はない。

| 操作 | 対象と効果 |
|---|---|
| Linux 環境の終了 | Workload Job を終了する。Supervisor は終了結果の処理を続けられる |
| Supervisor 障害 | sessiond が Session Job を終了する。Supervisor が PID を登録する前の Task も対象になる |
| 新しい確保の禁止 | Workload Factory を revoke する。既存 Task の終了は別途 Job に要求する |

Task の生成と実行開始を確定できるのはカーネルである。自己 Task に SPAWN を持つプログラムは、Supervisor に通知せず子を作れる。Supervisor が子の登録途中に落ちる場合もある。全 Task の一括終了を保証するため、Task の公開と所属の登録を一つの操作として行い、終了中の枝への登録を閉じる。

PID、Linux の SID・PGID、ログイン、終了猶予、再起動、デバイスの許可、CPU 配分は Job の状態に含めない。停止と再開は個別 Task の操作を使う。

## 2. 所属を決める規則

1. 起動時にカーネルが Root Job を作り、最初の Task を所属させる。起動契約で初期管理者に Root Job の管理 FD を渡す。通常の Task に自己 Job FD を自動で追加しない。
2. `job.create` は親 Job FD の DELEGATE を要求する。新しい Job は空の Active で、親の付け替えはできない。親 FD が持たない管理権限を子 FD に追加できない。
3. `task.create` の Job 指定が −1 なら呼出 Task の Job に所属する。SPAWN の検査に用いた主対象 Task FD が別の Task を指していても、呼出元から所属を決める。
4. 明示指定では Job FD の USE に加え、指定先が呼出元の所属 Job 自身またはその子孫であることを検査する。祖先や隣のセッションの FD を受け取っても、そこに子を作ることはできない。通常の生成に親 Job FD を要求しない。
5. `task.clone` は常に自己 Task の所属を引き継ぐ。Factory を変えても Job は変わらない。新しい枝を使うアプリは、起動側が最初の Task を `task.create` するときに分ける。既存プロセスの fork と exec だけでは別の枝に移動しない。
6. `task.replace` は実行側の所属を保持する。準備用 Task は既定 Factory と Job の両方が実行側と一致するものに限る。Thread は所属 Task に従う。
7. 所属の制約は Task の生成先に適用する。他の Job の管理 FD を渡す行為自体はその Job への操作権限を委譲する。管理 FD は発行時に用途を限定し、Linux Task に配布しない。

## 3. ABI と権限

[入口 4 の操作表](kernel-structure.md#job-abi) を番号の正本とする。既存の権限ビットを Job 型に対して解釈する。

| 操作 | 主対象 | 入力 | 成功結果 |
|---|---|---|---|
| `job.create` | 親 Job の DELEGATE | 課金用 Factory、生成 FD の属性と権限 | 子 Job FD |
| `job.query` | Job の INSPECT | なし | 状態、直下の未終了 Task 数、直下の未完了子 Job 数、終了理由 |
| `job.terminate` | Job の CONTROL | 終了理由 | 受付済みなら 0。完了は WAIT で観測 |
| `task.create` の明示指定 | Task の SPAWN と Job の USE | 新 Task の作成条件に Job FD を追加 | 子 Task FD |
| `wait.once` / `wait.control` | Job の WAIT | EXITED 条件 | 終了完了を一回待機または購読 |

### 要求と応答の型

状態と個数は固定幅の整数で表す。C と Zig は同じレイアウトを使う。

```c
enum pacha_job_state {
    PACHA_JOB_ACTIVE = 1,
    PACHA_JOB_TERMINATING,
    PACHA_JOB_TERMINATED,
};

struct pacha_job_info {
    uint32_t state;
    int32_t reason;
    uint64_t tasks;
    uint64_t children;
};

struct pacha_new_task {
    struct pacha_create create;
    int32_t job;
    uint32_t reserved;
    struct pacha_list initial;
};
```

`job.create` は既存の `pacha_create`、`job.terminate` は `pacha_reason` を使う。Job 本体は選択した Factory の K、受信 FD 表は受取側の K に課金する。所属リンクは Task 本体に含める。新しい予算枠は作らない。

`job.query` の個数は直下だけを数える。終了済み Task FD や完了した子 Job FD が残っていても個数に含めない。Active の理由は 0。親からの終了時は先に自分の終了が確定していた枝の理由を上書きしない。

`job` の既定値は明示的に `PACHA_NO_FD` を設定する。ゼロ初期化では FD 0 を指定するため、全作成箇所を点検する。`reserved` は 0 に限る。公開 FD 種別では Job が Task の直前に位置する。

### 失敗条件

| 条件 | 結果 |
|---|---|
| 主対象または明示した所属先の FD が無効、種別が異なる | BAD_FD |
| 必要な権限がない、権限の上限を超える、生成先が呼出元の枝の外にある | DENIED |
| Job 指定が −1 未満、予約フィールドが非ゼロ | INVALID |
| 親または祖先が終了中で、新しい Job や Task を作ろうとした | CLOSED |
| 課金先の予算が不足した | QUOTA |
| 実体の確保に失敗した | NO_MEMORY |

生成失敗時には新しい FD、所属リンク、予約を残さない。終了要求を受け付けた後の完了は EXITED で確認する。呼出側の待機期限が切れても終了処理は継続する。

## 4. 状態と寿命

```mermaid
stateDiagram-v2
    [*] --> Active: 公開
    Active --> Active: 空になる、または再び生成
    Active --> Terminating: 自身または祖先に終了要求
    Terminating --> Terminating: 既存 Task と子の終了を回収
    Terminating --> Terminated: 直下の Task と未完了の子がともに 0
    Terminated --> [*]: 最後の参照を解放
```

- **Active** は空でも再利用できる。空であることは EXITED の成立条件にしない。
- **Terminating** は生成と開始を拒否する。終了要求は非同期で、同じ Job への再要求は成功とし、最初の理由を保持する。呼出元自身が対象に含まれるときは復帰を保証しない。
- **Terminated** は再利用できない。EXITED は以後も成立する。問い合わせと待機で結果を消費しない。再起動時は新しい Job を作る。

Job FD の close だけで所属 Task は終了しない。Task は終了確定まで Job への参照を保持し、子 Job は親への参照を保持する。親から子への一覧と Job から Task への一覧は所有参照にしない。空かつ外部参照のない Active の葉は親から外して回収する。終了処理と購読通知が使う参照は処理完了まで別に保持する。

Task は Thread がまだない Draft の段階から数える。終了要求を受けた Draft は外部の Task FD が残っていても終了へ進める。Task の実行権を全 CPU から回収し、終了結果を確定したときに一度だけ一覧から外す。Zombie の情報を保持するために Job の完了を引き延ばさない。

Job の終了後も外へ転送したメモリ、デバイス、終了結果を読む FD などが生きている場合がある。資源の全返却は Factory の台帳で別途確認する。

## 5. 競合と終了処理

[job.c](../../kernel/core/job.c) は Task の公開・回収と同じ編集区間で木を更新する。生成先の検査から初期 FD の設定、監督 FD の公開まで、別 CPU による終了開始は割り込まない。初期 FD の設定に失敗した Task は公開せず、通常の終了処理で一覧から外す。IPC やスケジューラの通常経路は木を走査しない。

### 終了の確定点

終了要求は対象を Terminating にした時点で確定する。親から子へ反復走査し、各枝の受付を閉じてから所属 Task に終了を要求する。すでに終了中の枝は最初の理由を保持する。進行中の replace は、先に所有 Thread の終了で予約を解き、実行側と準備側の両方を終了対象にする。

全枝の停止要求を同じ編集区間で発行するため、対象が大きいほど他 CPU の編集待ちが長くなる。走査には登録済みの親・兄弟リンクを使い、再帰や追加のメモリ確保を行わない。遠隔 CPU の実行権返却をこの区間内で待たない。

### 完了の確定点

[Task の回収](../../kernel/core/sys_resources.c)で終了済み Task が離脱する。直下の Task と子 Job が両方なくなった Terminating の枝を親から外し、Terminated を公開して EXITED を通知する。親も完了条件を満たす間は上へ進む。既に空の枝は終了要求の走査から戻る時点で完了できる。

## 6. セッション管理との契約

カーネルは初期 Task の FD 5 に Root Job、FD 6 に Root Factory を設定する。bootstrap は root 起動時にこれらを FD 7 と 8 へ移す。ストレージ経由では storage_boot が root に引き渡す。

[root](../../userland/root/session.c) は Sessions Job を作り、内側に [sessiond](../sessiond.md) を起動する。sessiond は IPC の要求ごとに Session Job を生成し、その直下に Supervisor と Workload Job を置く。Supervisor が途中で終了した場合は sessiond が Session Job を終了する。sessiond が落ちた場合は root が Sessions Job 全体の EXITED を待ってから予算を失効させる。

## 7. よくある操作の違い

| 操作 | 生成受付 | 既存 Task | 課金済みの資源 |
|---|---|---|---|
| Job FD を閉じる | close 自体は終了要求を発行しない | 継続 | 各資源の寿命に従う |
| `factory.revoke` | 対象 Factory と子孫からの新規確保を遮断 | 継続。追加確保は失敗し得る | 使用中の資源を保持 |
| `job.terminate` | 対象 Job と子孫への新規所属を遮断 | 終了処理を開始 | 外部参照があれば終了後も保持 |
| Job の EXITED を確認 | 対象の枝は閉鎖済み | 未終了の Task はゼロ | 予算の返却状況は [Factory の台帳](factory.md#1-予算の読み方) で確認 |

## 8. 検証条件

| 対象 | 確認する性質 |
|---|---|
| Frama-C・所属 | 一つの未終了 Task は一つの Job にだけ現れる。親リンクに循環がなく、直下の個数と一覧が一致する |
| Frama-C・終了 | 状態は単調に進み、完了時に未終了の子孫はない。重複した終了要求と終了報告で個数が減り過ぎない |
| Frama-C・生成失敗 | 権限、祖先検査、予算、FD 枠の各失敗で所属・予約・参照が残らない |
| ホスト競合試験 | create、clone、start、replace と祖先 terminate の前後を入れ替え、閉じた枝に実行可能な Task が残らない |
| QEMU・1/2/4 CPU | 実行中、IPC 待機中、停止中、Thread なしの Task を含む深い木を終了し、兄弟 Job の進行と複数待機者の完了を確認する |
| 資源不足 | K/U が尽きた状態で終了できる。外部のメモリ FD を保持したまま EXITED を観測し、最後の close 後に課金が返る |
| userland | Supervisor への登録前に親を終了し、残った子を Session Job で回収できる。別セッションの PID 1 は動き続ける |
