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

## x86_64 の FS・GS 基底

CPUID の leaf 7、subleaf 0、EBX bit 0 が立つ CPU では CR4.FSGSBASE を有効にする。BSP と AP の対応が異なる場合は、移動先で命令が使えなくなるため起動を止める。非対応 CPU では従来どおり `thread.tls` で更新できる。

同じ Thread に直帰するときは実レジスタを維持する。退避時は実際の FS 基底と SWAPGS の交換相手にあるユーザー GS 基底を保存する。カーネルの GS は CPU 固有領域を指したままにする。FS 基底の保存復元には対応 CPU で RDFSBASE・WRFSBASE、それ以外で MSR を使う。

`thread.tls` の引数は従来どおり下位半分に限る。実行文脈の FS・GS はユーザー命令で設定可能な上下両方の 48 ビット正準値を保持する。カーネルはこれらをポインタとして参照しない。非正準値の復元は拒否し、RIP と RSP は引き続き下位半分に限る。

## 通知と例外

thread.signal_stateで配送入口とマスクを設定する。TaskとThreadはそれぞれ番号1〜64の保留枠を一つずつ持つ。ビット0が番号1に対応する。同じ宛先と番号が保留中なら最初の値を保持してLIMITを返す。ユーザー復帰時にマスク外のThread宛て、次にTask宛ての順で、最小番号を一件選ぶ。Task宛ては受け取るThreadが一度だけ取り出す。停止中に通常の待機が取り消されても、配送は再開まで待つ。

`thread.signal_defer` は自分の Thread の待機中に非同期信号を保留する。IPC は `PACHA_DEFER_IPC`、wait.once・next・sleep は `PACHA_DEFER_WAIT` で選び、両方を指定できる。未定義ビットは INVALID で旧設定を保つ。初期値と Task 置換後は 0 で、0 を設定すれば通常の取消に戻る。シグナルマスクの変更やハンドラからの復帰では変化しない。

[配送処理](../../kernel/platform/x86_64/signals.c) は、信号送信時と待機登録後の再検査に同じ判定を使う。対象の呼出しが保留中なら信号で待機を取り消さず、完了処理が済んでから配送する。Task 宛ての信号は他の配送可能な Thread も受け取れる。期限、明示的な取消、終了要求、同期例外、futex の扱いは変わらない。無期限の待機では信号以外の起床手段が必要になる。

handlerの登録時にrestoreで代替スタック上端を指定する。0なら通常スタックのred zoneを避ける。配送先はRDIのpacha_signal_frameから原因と文脈を読む。同期例外ではsignal.numberを0とし、vector、address、errorに例外番号、障害番地、CPUエラーコードを渡す。配送できない同期例外やフレームの作成失敗ではTaskを終了する。Pagerが供給を拒否した場合、配送入口があれば元の障害番地とエラーコードで例外14を配送する。入口がなければ待機していたThreadを終了する。

復帰要求はhandlerを0、restoreをフレームの番地にする。XStateはカーネル内に保存する。
復帰時はThreadごとの配送世代を照合し、ユーザー用の命令位置、スタック、FS・GS、変更可能なフラグだけを復元する。特権フラグとセグメントはカーネルが設定する。検査失敗時には配送中の状態を保つ。

## 保護キーを使う実行文脈

`thread.enter` は自分の Thread にだけ作用する。入力は `pacha_domain` で、
非ゼロのユーザー復帰先と、通常の文脈検査を通るレジスタが必要になる。
PKU 非対応なら DENIED、信号配送中なら BUSY、配送先に代替スタックがなければ
INVALID を返す。成功時は PKRU を 1 にして鍵 0 のデータアクセスを禁止し、入力文脈に移る。
他の鍵は開くため、呼出元は公開する領域を事前に分ける。

次の SYSCALL は操作番号を解釈せず、登録した復帰先に移る。GS と PKRU は登録時の値、
フラグは 0x202、RCX と R11 は SYSCALL が保存した復帰先とフラグになる。
FS と RSP は実行側の値なので、復帰先は参照前に検査する。
この区別は Thread のカーネル領域に保持し、WRPKRU で変更できない。
信号配送では登録時の権限でハンドラを実行し、復帰時に中断した権限を戻す。
Task 置換成功時には旧文脈を破棄する。

`memory.key` は MAP 権限のある Task の既存ページ範囲に鍵 0～15 を指定する。
権限の上限、共有元、物理ページは変更しない。鍵は memory.query の旧予約欄で返す。
既存の構造体の寸法と操作番号は変わらない。新しい写像の既定値は 0 で、
PKU 非対応 CPU では鍵によるアクセス制限は働かない。
