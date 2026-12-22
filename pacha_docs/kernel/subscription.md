# Subscription — 待機と永続購読

[Wait ABI](kernel-structure.md#wait-abi) ・ [Thread](thread.md) ・ [FileD](../filed.md)

## 一回の待機

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Arming : 新しいトークンを予約
    Arming --> Idle : 登録失敗で予約を返却
    Arming --> Armed : 登録を公開
    Armed --> Done : 成立・期限・取消の一つが勝つ
    Done --> Idle : 結果を引き取り登録を撤去
```

登録後に成立条件を再確認する。登録途中のエッジ通知は保留する。永続購読は登録と通知待ちの列を保持し、各Threadが待機のたびにトークンを更新する。futexの値比較と登録は同じキーのwakeに対して不可分にする。

| 完了時点 | 完了側 | 進行を担う主体 |
|---|---|---|
| Runningで休眠確定前 | 結果を保存 | 呼出元が休眠直前に再確認して返る |
| Saving中 | 結果だけを保存 | 旧CPUの退避完了処理がReadyへ移す |
| Blocked | 実行許可があれば一度だけReadyへ | キュー所有CPU。停止中は再開処理 |
| 古いトークン、既にDone | 参照だけ返す | 当選した完了処理 |

wait.cが完了権を取得し、sched.cが休眠判定と実行状態を更新する。両者を同じスレッドの排他で直列化する。登録解除やユーザー出力のために排他を持ち続けない。

## 待機条件

`wait.once` と永続購読は同じ条件を使う。`wait.once` は成立した対象の件数を、`wait.next` は登録ごとの成立ビットと cookie を返す。

| 対象 | 指定できる条件 |
|---|---|
| Pipe 読み取り端 | READABLE、PEER_CLOSED |
| Pipe 書き込み端 | WRITABLE、PEER_CLOSED |
| IPC 端点 | READABLE、WRITABLE、PEER_CLOSED |
| Event | READABLE、WRITABLE |
| Timer | READABLE |
| Job、Task、Thread | EXITED |

`PEER_CLOSED` は対端が閉じたことを示す。切断で待機を終える利用者は明示的にこの条件を含める。[Pipe](io.md) では未読データと切断が同時に成立する。IPC 端点では閉鎖後の送受信は CLOSED になり、読み書き可能条件は成立しない。

## 永続購読

- 登録は購読と対象FDの組ごとに一つ。対象には端点、Pipe、Event、Timer、Job、Task、Threadを指定できる。購読の入れ子はINVALID。重複ADDはBUSY、未登録のMOD・DELはBAD_FD。DELの条件・フラグ・cookieは0とする。
- 対象のclose・replaceはFD番号を再利用する前に該当登録と未取得イベントを撤去する。残りの監視は継続する。最後の購読FDを閉じると全登録を外し、待機者にはCLOSEDを返す。
- 既定はレベル通知。条件の成立中は取得後に列の末尾に戻す。EDGEは不成立から成立への変化を条件ごとに記録する。取得前に成立しなくなった条件は取り除く。ONESHOTは一度取得したらMODまで無効になる。ADD・MODは登録時点で既に成立している条件も拾う。
- EXCLUSIVEは同じ通知元の条件ごとに一つの排他登録を選ぶ。前回の位置から巡回し、待機者のいる購読を優先する。通常登録にも通知する。一つの購読内では新たに列に入った登録ごとにFIFOの先頭を一人起こす。先に他Threadが取得した場合は元の期限で待ち直す。
- 登録数はFactory予算とFD表に従う。nextの出力は1〜16件で、各登録は一回の結果に高々一度だけ現れる。cookieは登録者が指定する64ビット値で、カーネルが参照先を解釈することはない。

**同期と寿命**

登録変更と最終撤去は編集区間で行い、FD表の拡張をまたいでスロットのアドレスを保持しない。通常のIPC・IOからの通知とnextは参加区間でも進められる。通知元の排他内で条件の変化を調べ、該当購読の排他で準備完了列と待機列を更新する。順序は通知元→購読→Thread→CPU。nextは通知元を取り直さず、空判定と待機登録を一つの排他区間で行う。通知時の追加確保はない。
