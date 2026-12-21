# sessiond — セッションの生成と回収

sessiond は管理用の IPC 端点で起動要求を受け取り、一回の生成ごとに専用の [Supervisor](lpr-supervisor.md) と二つの [Job](kernel/job.md) を作る。同じプロファイルを何度でも起動できる。管理対象の数は root の起動サービス数に含まれない。

## 所属と予算

```text
Root Job                           Root Factory
├── root                           ├── root、sessiond の実行資源
└── Sessions Job                   └── Sessions Factory
    ├── sessiond                       ├── Session A Factory
    ├── Session Job A                  │   ├── Supervisor Factory A
    │   ├── lpr_supervisor A           │   └── Workload Factory A
    │   └── Workload Job A             └── Session B Factory
    │       ├── PID 1                      ├── Supervisor Factory B
    │       └── 子 Task                    └── Workload Factory B
    └── Session Job B
        ├── lpr_supervisor B
        └── Workload Job B
            └── PID 1
```

[root](../userland/root/session.c) は sessiond を起動するたびに Sessions Job と Sessions Factory を一組作る。root は外側に残るので、sessiond が応答できなくても枝全体を終了できる。sessiond はサービス側の既定 Factory で動き、管理用の記録、監視、Job 本体もそこに課金する。セッションへの委譲枠を使い切っても、既存のセッションを回収できる。

| sessiond の FD | 対象 | 権限 |
|---|---|---|
| 0〜2 | 標準入出力 | 入力は READ、出力は WRITE。それぞれ TRANSFER |
| 3 | 自己 Task | MAP、SPAWN |
| 4 | 準備通知 | WRITE。起動時に消費 |
| 5 | Sessions Job | DELEGATE、USE、CONTROL、WAIT、INSPECT、TRANSFER |
| 6 | Sessions Factory | DELEGATE |
| 7 | 管理 IPC の受信端 | RECV、WAIT |

[子の起動処理](../userland/sessiond/src/launch.c)はプロファイルごとに指定された二つの上限の合計に、子 Factory の管理領域 4 KiB を加えて Session Factory を確保する。ページ上限は両者の合計。Supervisor に渡す管理 FD は自分の Workload Job と Workload Factory に限る。

## 管理 IPC

[要求と応答](../userland/sessiond/include/session.h)は固定長で、添付 FD は受け取らない。[session_call](../userland/sessiond/include/client.h) の戻り値は通信結果、応答の `status` は操作結果。使用していない欄はゼロで送る。

| 操作 | 入力 | 成功時 |
|---|---|---|
| `SESSION_CREATE` | `profile` に最大47文字の登録名 | `id` と STARTING。Supervisor 起動後に返す |
| `SESSION_QUERY` | `id` | 現在の STARTING、RUNNING、STOPPING |
| `SESSION_STOP` | `id` | STOPPING。再要求しても終了期限は延長しない |

管理端の CALL を持つサービスはその sessiond 配下の全セッションを操作できる。ログイン管理者など信頼するサービスだけに付与する。ID は照合に使い、同じ管理端の寿命内で再利用しない。sessiond の再起動時に管理端も作り直す。古い ID を新しい端点で使ってはならない。

未知のプロファイルは INVALID、存在しない ID は CLOSED。予算の委譲に失敗すれば CREATE が QUOTA を返す。PID 1 の起動失敗は CREATE 成功後にも起こり得る。RUNNING を確認してから利用を始める。CREATE の返信に失敗した場合、sessiond は生成した枝を終了する。呼出側は通信失敗時に生成を自動再送しない。

## 終了と回収

[イベントループ](../userland/sessiond/src/main.c)は管理端、準備通知、Supervisor Task、Session Job を一つの Subscription で監視する。通知の識別には発行済み ID と種別を使い、古い通知が同じ FD 番号の新しいセッションを終了させないようにする。

- STOP を受けると Workload Job を終了する。Supervisor が残った子の終了を確認してから抜ける。期限内に抜けなければ Session Job 全体を終了する。
- 監督役の消失、準備通知の異常、起動期限切れでも Session Job を終了する。EXITED を受けてから Session Factory を失効させ、管理 FD を閉じて ID を削除する。以後 QUERY は CLOSED を返す。外部に転送された資源の予算は最後の参照を返すまで残り得る。
- sessiond の消失時は root が Sessions Job を終了し、EXITED を確認してから Sessions Factory を失効させる。再起動の回数と間隔は root の通常のサービス設定に従う。

## ビルドと試験

```sh
python3 -B userland/sessiond/build.py userland/sessiond/tests/profiles.toml .artifacts/phase3-root/sessiond.elf
python3 -B userland/sessiond/tests/boot.py
```

[プロファイル](../userland/sessiond/tests/profiles.toml)に静的な native ELF または C ソース、監督用と実行用のバイト・ページ上限を指定する。`ready_timeout_ms` と `stop_timeout_ms` は省略時に各 2000 ms。ビルド時に Supervisor と初期プログラムを sessiond.elf に埋め込む。管理要求から任意のファイルパスを指定する操作はない。

[root の配線例](../userland/sessiond/tests/sessions.toml)では `sessions` の予算を持つサービスに FD 5・6 を予約し、FD 7 に管理端を配置する。試験用の起動構成は動的生成、同一構成の並行実行、予算不足、準備期限、個別停止を検査する。[障害試験](../userland/sessiond/tests/recovery.toml)では準備通知の読み出し時に sessiond を異常終了させ、再起動と全ページの回収を検査する。通常の起動構成には試験用のプロファイルを含めない。
