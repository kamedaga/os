# SMP・割り込み・クロック

**実行権を渡せるのは旧CPUが退避を確定した時点。古い物理ページを返せるのは旧変換を使えるCPUがなくなった時点。**
IPIは相手に再検査を促す。送信や割込み受理だけで、退避完了やページの再利用を決めない。

CPUの特権状態、割込み配送、実行権、アドレス空間の寿命はカーネルが管理する。
Threadの生成、許可CPUの指定、通信相手と共有領域の選択は[初期プログラム](../../userland/boot_smoke/smp.c)が既存ABIで行う。
[Schedulerの選択規則](kernel-structure.md#scheduling)と[試験の再現方法](../../kernel/tests/README.md)も参照。

## 起動とCPU固有状態

| 実装 | 責任 |
|---|---|
| [acpi.zig](../../kernel/platform/acpi.zig) | RSDPからXSDTまたはRSDTを辿る。物理範囲、長さ、チェックサムを検査し、MADTから有効なCPU、Local APIC、IOAPIC、ISA割込みの上書きを取得する |
| [smp.zig](../../kernel/platform/x86_64/smp.zig)・[boot_memory.zig](../../kernel/platform/boot_memory.zig) | MADTとLimineのCPU集合を照合する。BSPは論理CPU 0、他は密な添字とし、宛先のAPIC IDは別表に保持する。APICをUC・RW・NX・Supervisorで写像し、各APにスタックを確保する |
| [entry.S](../../kernel/platform/x86_64/entry.S)・[cpu.zig](../../kernel/platform/x86_64/cpu.zig) | APはローダーの写像で引数を読み、カーネルCR3と自CPUのスタックへ切り替える。各CPUが自分のGDT、TSS、IST、MSR、XStateを設定する。IDTはBSPが初期化して共有する |
| [apic.c](../../kernel/platform/x86_64/apic.c) | PICとIOAPICをマスクする。CPUID.15hの水晶周波数と比率、[FADTのPMタイマー](https://uefi.org/sites/default/files/resources/ACPI_Spec_6_4_Jan22.pdf#page=179)、PITチャネル2の順で基準を選び、TSCと16分周のLocal APICタイマーを較正する。IRQ0の配送は例外試験用の像で確認する |
| [smp.c](../../kernel/platform/x86_64/smp.c)・[local.h](../../kernel/platform/x86_64/local.h) | GSにCPU固有領域を接続する。BSPが共通の初期状態を公開し、各APが退避形式とAPIC IDを確認して準備完了を返す。全員の準備後にスケジューラを開始する |

起動では[LimineのBase Revision 4](https://github.com/limine-bootloader/limine-protocol/blob/trunk/PROTOCOL.md#base-revision-4)と
[MP応答](https://github.com/limine-bootloader/limine-protocol/blob/trunk/PROTOCOL.md#mp-multiprocessor-feature)を使う。
CPU集合は起動時に固定する。xAPICの物理宛先は0〜254、IOAPICは最大16基。CPU間で同期したTSCと共通のAPICタイマー周波数を前提とする。

## 割込みと実行権

SYSCALLはFMASKで割込みを禁止し、SWAPGS後に自CPUのRSP退避先とスタックを使う。
IRQ・例外は保存CSで入口を分ける。NMI、二重障害、機械検査はGSの交換途中でも専用ISTで診断する。
ユーザーからのIRQではカーネルCR3に戻り、通常ロックを待つ前にEOIを返す。
[ユーザー入口](../../kernel/platform/x86_64/user.c)でRCX・R11を含む汎用レジスタ、復帰フレーム、FS/GS、XStateをThreadに保存する。
カーネル内のマスク可能割込みは確認と応答だけを行い、中断元へ戻る。切替は[通常スタック上のschedule](../../kernel/platform/x86_64/schedule.c)で行う。

```mermaid
stateDiagram-v2
    New --> Ready: start
    Ready --> Running: sched_dispatch
    Running --> Saving: sched_save と退避ID発行
    Saving --> Ready: 量子満了・yield・待機完了
    Saving --> Blocked: 待機継続・停止
    Saving --> Dead: 終了確定
    Ready --> Blocked: 停止
    Blocked --> Ready: 待機完了かつ停止解除済み
    Blocked --> Dead: 終了
    Ready --> Dead: 終了
    New --> Dead: 起動権消滅・終了
```

- [sched_saved](../../kernel/core/sched.c)が元CPUと退避IDを照合し、実行権を一度だけ返す。Saving中は元CPUが所有し、他CPUは待機の結果だけを確定できる。
- 競合時の量子は2 ms。満了時に実行時間を重みで補正して加算し、Readyへ戻して最小の仮想実行時間を選ぶ。除算の余りはThreadに持たせ、CPU移動時も引き継ぐ。重み変更時は旧重みで直前の区間を精算し、余りだけを新しい重みで換算する。ユーザーを中断したIRQの計上区間は量子から除く。
- 次の割込みは量子、待機期限、タイマー、CPU 0でのDMA停止再検査とUART再送の期限の最小値をLocal APICの単発タイマーに設定する。単独実行なら量子は不要。期限が一つもなければタイマーを止める。
- [候補選択と移動](../../kernel/core/parallel.c)はキューを離してThread → CPU番号順のキューで取り直し、所属と候補を再確認する。空きCPUは移動可能なReadyだけを引き取る。移動先の基準値に元の超過分を加え、CPUごとの時刻差で順番が変わるのを防ぐ。

## 並行実行と資源の寿命

[parallel_enter](../../kernel/core/parallel.c)は自CPUの参加記録を立て、編集開始とすれ違ったら記録を消して再試行する。
編集側はチケット順に新規参加を止め、既存の参加者が全員退出したら所属や参照関係を変更する。
参加公開と編集開始の双方でstore→loadを逐次一貫順序に置く。参加中に再入、CPU移動、編集への昇格は行わない。

[SYSCALL入口](../../kernel/platform/x86_64/user.c)は元のCR3のまま `parallel_try_enter` を一度だけ試す。
編集と競合したら参加を待つ前に空間を離脱する。参加できても、退去要求・凍結・実行権の変更・期限到来・信号配送などがあれば通常のスケジューラへ戻る。
同じThreadに直帰する場合もCPUキューの排他内でユーザー時間とカーネル時間を精算し、必要ならタイマーを早める。
yieldで譲る相手がいない場合は量子を更新する。待機や編集に移る前に拡張状態とTLSを保存する。

| 経路 | 保護範囲と確定点 |
|---|---|
| 生成・匿名ページの初回配置 | 共通の割当ロックでFactory課金、Buddy、Slabと生存リストを保護し、次にTaskのFD表・空間を保護する |
| FD参照・端点間IPC | Taskで権限と固定を確定する。転送のないSEND・CALL・NOTIFY・TAKEは端点を保持してTaskを離し、出力固定の解除前に取り直す。受信・返信はFDを発行・消費するため表を保護し続ける |
| Pipe・Eventの転送 | 範囲の列を複製し、参照先をすべて検査・固定してからTaskを離す。対象は保持参照、データはストリームの排他で保護する。監視の有無はFD番号に依存せず、対象に保持する購読数から判断する |
| 自空間の照会・時計・futex | 自Taskの写像、実行中の自Threadの時計、起動時に確定した時計の値を参照できる。futexのキーが未登録なら、比較不一致または起床数0をTaskの保護下で確定できる。登録・待機者の操作は編集区間で再検査する |
| ログと乱数 | 固定したバッファを使い、乱数の生成状態は要求ごとに持つ。ログのカーソルとデータだけを専用ロックで保護する。BSPは一回64バイトまでUARTへ送り、送れなければ300 µs後に再試行する。32回進まなければ次の書込みまで送信を休止する。ログの保持と読取りは続ける |
| 待機完了と起床 | 通知元 → Thread → CPUキューの順。期限を登録したCPUの列から外してから宛先を選ぶ。IPIはすべてのロックを離した後に送る |
| 所属・権限の変更 | Task・Thread制御、FDの転送準備や返信先予約、複数FD監視、PI、VMの構造変更は編集区間で直列化する。共有元の変更、COW、監視中の対象への操作などで範囲を広げる場合は副作用の前に `SYS_RELOCK` を返し、入口から再検査する |
| 最後の参照 | [回収処理](../../kernel/core/sys_resources.c)は端点対・ストリームの候補を重複なく登録し、編集区間で回収する。子FactoryやTaskの終了など、所有関係に沿う回収では生存リストも検査する |

[ロック順位](../../kernel/core/lock.c)はFactory → FD表 → 対象資源 → Thread → CPU。同順位は安定IDの昇順で取り、逆順に解放する。
単純なIPC、通常の実行選択、期限付きsleepは各CPUが並行して進められる。編集中はこれらも参加を待つ。

## 待機と遠隔起床

[IPC](../../kernel/core/ipc.c)の受信・通知取得では条件検査と待機登録を一つの端点ロック内で行う。
返信・取消・期限はThreadと待機トークンを照合し、最初にARMEDからDONEへ進めた処理だけが結果を確定する。
返信後の受信待ちは受信だけを再開する。配送済みの要求や消費済みの返信FDを再送しない。

| 完了時のThread | 次の処理 |
|---|---|
| Running | 元CPUが休眠を見送り、保留中のシステムコールを再開する |
| Saving | 元CPUが退避確定時に結果を検査し、Readyへ戻す |
| Blocked | 完了側がReadyに入れる。停止中なら停止解除側が再検査する |
| 終了中・トークン不一致 | 再投入しない |

[期限と監視](../../kernel/platform/x86_64/wake.c)はCPU別の期限列、通知済みのFD待機、ページ要求の一覧に分ける。
待機期限は休眠を確定したCPUに登録する。[タイマーFD](../../kernel/core/io.c)は作成したCPUの期限列に残り、
別CPUが現在の最短期限より早く設定した場合は所有CPUへ再選択IPIを送る。
WAIT_ONCEで単一のIPC端点の読取り・切断を待ち、入力をTask内で固定できる場合は、端点ロックの下で成立確認と待機登録を連続して行う。
条件が成立すると同じロックの下で件数1を返す。閉鎖・置換時は元のFDの参照を返す前に、同じ表と番号の待機だけを取り消す。
起床時にFD世代が変わっていれば、通知元の最後の保持を解く前に編集側に戻り回収する。
複数FDや書込み条件などを待つ場合は対象の端点対・ストリームの通信を編集側へ戻す。通知元から再検査列に登録し、通知元の排他を解いてから成立件数を数える。

遠隔キューへ投入したCPUは送信先を自CPUのビット集合に記録し、解放後に宛先ごとに通知する。
複数CPUでIPCまたはWAIT_ONCEの待機に入り、自CPUのキューが空なら、キューロックを解く前に `polling` を公開する。
ロックと参加記録を解き、割込みを許可して、退避時刻から最長6 µsまたは次の待機期限まで応答を待つ。
送信側はこの印を原子的に解除できたときだけ再選択IPIを省く。受信側は割込みや時間切れでも印を消し、スケジューラでキューと期限を再検査する。
印がない場合は再選択IPIを送る。単独実行中のCPUに2本目が入った場合も同様に通知する。
idleでは割込み禁止のままキューを最終確認し、空ならタイマーを設定してロックと参加記録を解き、連続した `sti; hlt; cli` で待つ。

## TLB shootdown

[tlb.c](../../kernel/platform/x86_64/tlb.c)はPCID無効・ユーザーPTE非Globalで動作する。退去の確認はCPU自身のCR3切替と対応づける。

1. ユーザー復帰前に参加区間でアドレス空間を有効にし、CPUの `active` に公開する。離脱時はカーネルCR3へ戻してから `active` を消す。直帰するSYSCALLでは元の空間への参加を維持する。
2. 変更元は対象を保持し、編集中に対象CPUを調べて再参加を止める。通常は対象空間と必要な出力先だけを止める。共有元の変更は全空間の再参加を一時停止し、破棄・縮小のIPIは該当する写像のあるCPUに絞る。
3. 編集区間を離れてIPIを送り、割込みを受けられる状態で対象CPUの離脱を待つ。同時に複数の変更元が待てるよう、再参加禁止は件数で持つ。応答が途絶えた場合は旧ページを返さず停止する。
4. 再び編集区間に入り、自分の禁止だけを外してFD世代と対象を再検査する。競合時は変更前に `AGAIN` を返す。確認後にCコアが写像を変更し、古いページと下位表を返す。
