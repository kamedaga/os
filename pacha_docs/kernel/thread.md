# Thread — 実行権、退避と例外配送

[Thread ABI](kernel-structure.md#thread-abi) ・ [Task](task.md) ・ [スケジューラ](kernel-structure.md#scheduling) ・ [SMP](smp.md)

```mermaid
stateDiagram-v2
    [*] --> New
    New --> Ready : start
    Ready --> Running : CPUがキューから取得
    Running --> Saving : block / yield / preempt / exit
    Saving --> Ready : 退避完了かつ再実行可
    Saving --> Blocked : 退避完了かつ待機中または停止中
    Blocked --> Ready : 待機条件と実行許可がそろう
    Ready --> Blocked : 停止要求
    Saving --> Dead : 退避完了かつ終了要求
    Ready --> Dead : キューから撤去
    Blocked --> Dead : 待機を無効化
    New --> Dead : 開始前の取消
    Dead --> [*] : 借用終了
```

| 状態 | キュー所属 | 実行権 | 更新の条件 |
|---|---|---|---|
| New / Blocked / Dead | なし | なし | Deadからの再起動は禁止 |
| Ready | ちょうど1本 | なし | 移動元と移動先を同時に保護 |
| Running / Saving | なし | ちょうど1 CPU | 所有CPUのみ退避完了を報告できる |

退避完了時は終了要求、停止要求、未完了の待機の順に確認する。いずれもなければReadyにする。停止中に確定した待機結果は再開まで保持する。直接IPC切替も同じ判定を通す。移動先が不適格なら通常選択に戻り、二重登録しない。

## 通知と例外

thread.signal_stateで配送入口とマスクを設定する。TaskとThreadはそれぞれ番号1〜64の保留枠を一つずつ持つ。ビット0が番号1に対応する。同じ宛先と番号が保留中なら最初の値を保持してLIMITを返す。ユーザー復帰時にマスク外のThread宛て、次にTask宛ての順で、最小番号を一件選ぶ。Task宛ては受け取るThreadが一度だけ取り出す。停止中に通常の待機が取り消されても、配送は再開まで待つ。

handlerの登録時にrestoreで代替スタック上端を指定する。0なら通常スタックのred zoneを避ける。配送先はRDIのpacha_signal_frameから原因と文脈を読む。同期例外ではsignal.numberを0とし、vector、address、errorに例外番号、障害番地、CPUエラーコードを渡す。配送できない同期例外やフレームの作成失敗ではTaskを終了する。Pagerが供給を拒否した場合、配送入口があれば元の障害番地とエラーコードで例外14を配送する。入口がなければ待機していたThreadを終了する。

復帰要求はhandlerを0、restoreをフレームの番地にする。XStateはカーネル内に保存する。
復帰時はThreadごとの配送世代を照合し、ユーザー用の命令位置、スタック、FS・GS、変更可能なフラグだけを復元する。特権フラグとセグメントはカーネルが設定する。検査失敗時には配送中の状態を保つ。
