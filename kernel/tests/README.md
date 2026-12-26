# Phase 1〜9の検証記録

Taskをまたぐ権限、課金先、CPU実行権をカーネルで一貫して管理する。
ホスト試験とx86_64向け静的ライブラリは同じCソースを使う。
新ABIは[共有Cヘッダー](../../abi/include/pacha/syscall.h)を正本とし、ホストからもZigのレジスタ入口を通す。

## 再現方法

リポジトリ直下から実行する。Zig 0.16.0とLinuxのホスト環境で確認した。

~~~sh
python3 -B tools/kernel_design/audit.py
gcc -std=c11 -Wall -Wextra -Werror -Wpadded -fsyntax-only abi/include/pacha/syscall.h
cd kernel
out=../.artifacts/core
mkdir -p "$out"
zig build test core kernel --cache-dir "$out/zig" --prefix "$out/out"
zig build-obj platform/kernel.zig -I../abi/include -O ReleaseFast -femit-bin="$out/kernel.o"
gcc -no-pie -std=c11 -Wall -Wextra -Werror -pthread -O1 -g -Icore \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    core/*.c tests/*.c "$out/kernel.o" -o "$out/checked"
"$out/checked"
for part in iommu remap pci_isolation pci_bar clock log; do
    gcc -no-pie -std=c11 -Wall -Wextra -Werror -O1 -g -Icore -Iplatform/x86_64 \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        "tests/x86/$part.c" "platform/x86_64/$part.c" -o "$out/checked-$part"
    "$out/checked-$part"
done
gcc -no-pie -std=c11 -Wall -Wextra -Werror -pthread -O1 -g -Icore \
    -fsanitize=thread -fno-omit-frame-pointer \
    core/*.c tests/*.c "$out/kernel.o" -o "$out/thread4"
"$out/thread4"
tests/x86/run.sh
tests/boot/run.py
python3 -B tests/boot/native.py
~~~

Frama-C、Why3、Z3をPATHに置き、同じkernelディレクトリから実行する。
Why3の検出設定は検証用のディレクトリに閉じる。

~~~sh
mkdir -p ../.artifacts/core
export HOME="$(cd ../.artifacts/core && pwd)"
why3 config detect
tests/wp.sh
~~~

## 呼出側とCの分担

- 保護境界での入力検査、領域の確保、実際の排他は呼出側が担う。初期化先には未使用の領域を渡す。
  予約、表、購読、待機者の記録は生存中に移動しない。権限を新規発行するcap_createは信頼された生成処理だけで使う。
- 通常の生成は共通の割当ロックでFactoryの課金と物理割当を保護する。
  続いてFD表、対象資源、Thread、CPUキューの順に取得し、同種は安定ID順で取得する。
  失効や所有関係の変更は全CPUの通常処理が参加区間を離れた後に実行する。
- TaskとThreadの生成時の参照は終了処理まで保持する。Taskを公開する前に外部FDを作り、
  Threadを公開する前にSTART付きFDを作る。生成を中止する場合は終了処理を呼ぶ。
  終了後は購読とタイマーを解除し、task_drainでFDを切り離して表の排他外でcap_dropする。
  表を破棄し、最後の参照を返した側が型ごとの回収を行う。charge_releaseとfactory_reapのlastも回収対象になる。
- wait_beginまたはwait_nextの後に通知元を登録し、wait_armで条件を再確認する。
  登録失敗ならwait_abortで取り消す。完了側はBlockedを起床させ、Savingは元CPUのsched_savedに委ねる。
  一回待機とタイマーには呼出側が用意した記録を使う。永続購読では登録ごとにSlabからWatchを確保し、対象FDの撤去前に外す。
- sched_targetは負荷の概算から候補を返す。Threadと選択先CPUを保護してから投入する。
  移動時は供給元の排他下でsched_candidateの結果を保持し、一度排他を離してから取得順を守ってsched_stealを呼ぶ。
  実行モード切替時にsched_accountで直前の区間を締める。割込みは最外周の時間だけを別計上する。
- task_cloneには子の課金先で作った空のアドレス空間を渡す。成功時に所有権を移し、失敗時には呼出側が回収する。
  task_replaceの取消後は、今回停止したThreadに対して実行許可を再検査して起床処理を呼ぶ。

## 結果と限界

| 対象 | 確認した内容 |
|---|---|
| resources.c | 参照の並行取得と返却、ID再利用、予算超過、失効、保留中の返却拒否、権限縮小、世代上限 |
| execution.c | 未起動Taskの回収、最後のSTART消滅、継承失敗、空間交換とFD再利用の競合、残予算0での交換確定、64番号の重複と消費、65番目のCPU、重み・端数・移動・割込み計上 |
| orders.c | 休眠、退避完了、FD置換、取消、IRQ、期限の180通り。登録途中の割込み、停止中の通知、再購読と古いタイマー |
| channels.c | 端点の課金巻戻し、配送前後の取消、返信権失効、FDの一括公開、Pipe折返し、周期超過、requeueとPI、4スレッドの排他 |
| channel_races.c | 返信と期限、登録と通知の同時実行を各300回。ThreadSanitizerでも確認 |
| syscall.c | 103操作の不正長と主対象指定、共有写像の寿命、権限縮小、監視中のFD再利用、別CPUからの重み変更、待機と終了、資源返却 |
| parallel.c | 4並列で実行選択とCPU間移動を500回競合させ、同じFactoryから4 Taskで2,000回のFD生成・複製・通信・回収を実行。2組のTask間で返信と休眠を合計1,000回競合させ、待機完了と再投入が一度だけであることを検査 |
| Zig・GCC | ホスト試験、ASan・UBSan、x86_64 freestandingライブラリのビルドが成功 |
| device.c | 装置の排他取得と課金、派生FD、圧縮されたMMIOの展開、割込みの確認・飽和・再開、停止未確認時の隔離 |
| Frama-C 33.0 WP | 対象57関数の690件を証明。契約は実装か宣言の直前に記載。詳細は生成先のwp/proof.log |

WPの対象は世代更新、予算の残量判定・加減算・確定、権限の部分集合、終了結果の読取り、
待機の完了権、移動時の加算上限、CPU実行権の返却、次の割込期限に加え、Buddyのブロック長、Slabの返却位置、実ページの参照追加と固定、固定状態の判定、仮想範囲の上限、COW時の書込み禁止、書戻し後のDirty判定を含む。Phase 3ではIPCの容量判定、返信権の切離し、通知消費、Pipeの転送量、PI依存の各段の判定、ロック取得順を追加した。Phase 4ではユーザー番地範囲と操作番号の上位ビット検査を追加した。
さらに通知の保留・選択可能なビット・一回の消費、物理領域の重複とBuddyの相方、補助表の添字、
無効化キューの折返し、仮想実行時間の端数と重み変更、APICの期限換算を検査した。
メモリでは指定範囲のゼロ化と重複しない範囲の複製、ユーザー領域の固定枚数の上限、
4段の表の幅と添字を検査した。ユーザー番地での最上位の添字は256未満になる。
領域の有効性と複製元・複製先の分離は呼出側の前提である。
[wp.sh](wp.sh)は選択した関数がそれぞれ一度ずつ検証対象になったことも確認する。
Why3 1.8.2はZ3 5.4.1を既知の版として認識しなかったが、検出されたZ3で証明を実行できた。
WPが生成しない整列と関数ポインタの検査、原子操作のメモリ順、並行実行全体の正しさは証明範囲に含まれない。
Phase 7では実行候補、停止条件、量子満了による再選択と移動先での仮想実行時間の計算を検査する。
次回割込みの期限が、量子・待機・タイマーの有効な候補の最小値となり、候補がなければ
`UINT64_MAX` となることも確認した。CPU別キューの64バイト整列に対応する機械定義は
`gcc_x86_64`。SMP排他はpthreadとQEMU、割込み配送はQEMUで確認した。

## Phase 2のメモリ管理

物理ページの再利用、別Taskへの公開、課金先の固定、CPUの変換の撤去をカーネルが担当する。
供給元の選択、ファイルの読書き、永続化の完了判定はPagerを使う側に残す。

| 処理 | 実装 | 検証 |
|---|---|---|
| 物理ブロックの分割・結合 | buddy.c | 非整列の領域、回収専用枠の分離、順不同の返却、誤った次数、物理不足時の予約取消 |
| 型別スロット | slab.c | 異なるSlabへの返却、途中の番地、二重返却、空ページの回収 |
| 参照と固定 | pages.c | pin中の最終参照消滅、解除後の返却、再利用時のゼロ化 |
| 圧縮された空間 | space.c | 512 GiBの予約、最後の表の確保失敗、再圧縮、複数写像の一括公開 |
| 共有とCOW | shared_memory.c、fault.c、aliases.c | 複製失敗時のFDと予算、保護変更、移動、縮小・再拡張、旧変換の応答遅延 |
| Pager | pager.c | 要求集約、待機・起床、貸出元の課金、切断、旧応答、別名からの再変更、書戻し失敗 |
| ページ変換 | platform/paging.zig | ホストから実際のPTEを走査。単一CPUのQEMUでCR3の切替、INVLPG、世代と現在のCR3を照合 |

[比較試験](vm_model.c)は2 MiB、1 GiB、512 GiBの境界で各1,000回、
固定シードで操作を選ぶ。各操作後に64ページ分の論理状態とCPUに公開した権限を調べる。
[断片化試験](memory.c)は空きページを一枚おきに戻し、物理的に隣り合う空きがない状態で空間、写像、末尾の葉を生成する。
途中の各確保点でNO_MEMORYを発生させ、課金、空きページ数、予約、凍結の解除を照合する。
別の試験で保護変更の最後の表だけ予算不足にし、権限と課金の復元を確認する。終了時はBuddyの再結合も検査する。

### 所有権と再試行

- 起動側は利用可能な物理領域ごとに直結写像と管理配列を用意し、管理配列を除いたページを登録する。
  Buddyと各Slabはそれぞれの操作を直列化する。予算は確保前に予約し、確定後の記録だけを格納先に移す。
  管理領域の課金単位はBuddyのブロック全体またはSlabの整列済みスロット。
- [空間とPagerのAPI](../core/memory.h)に渡す領域は検査・保持済みとする。
  複数空間にまたがる更新時は空間一覧を保持し、対象の空間と共有元の変更を直列化する。
  空間の生成と破棄には一覧の排他が必要。共有元の記録はオフセット順のリストで保持し、別名の検出時には登録済み空間を走査する。
- 4段の各表はCPU用1ページと補助情報用3ページを個別に確保する。補助情報の末尾2項目は表本体に置く。
  保護や範囲の変更時は必要な枝を展開してから確定する。失敗した展開も再圧縮する。
  実体化済みのページは参照を保持し、空間の複製時には私有の葉だけを書込み禁止にする。
- 利用者空間の上位参照を外しても、参加CPUの確認がそろうまで旧ページと下位表を保持する。
  AGAINで空間がfrozenなら対象空間を保持して排他を離し、参加CPUに世代を伝える。
  各CPUは自身のspace_ackで確認する。全CPUの確認後に元の操作を再試行する。
  中止時はspace_resumeで元の変換を再公開する。複数の空間が凍結された場合は各空間を処理する。
- faultがAGAINと非ゼロの要求IDを返したら、待機を登録し、再試行時には仮想番地から引き直す。
  pager_waitに渡すThreadと待機記録は登録解除またはpager_take_completionまで保持する。
  完了列から取り出したら、現在のトークンと実行状態を再検査して起床を処理する。
  ポートの最後の参照を失ったらpager_reapで切断し、完了列が残れば取り出してから回収を再試行する。
- pager_supply_fdは読書きとSHAREを許可した匿名ページを一枚単位で貸し出すか共有する。
  共有時は供給元と全共有先からの再変更を追跡し、外部参照がある間は通常のdetachを拒否する。
  貸出中は元側での再取得や破棄をBUSYにする。切断後の欠落ページはIOで失敗し、同じ範囲への再接続を許す。
  書戻しは全別名の書込みを止めてから固定済みの出力領域にコピーする。
  [shared_aliases](pager.c) では同一ページの複数写像、子への複製、移動、解除、保護変更、
  私有コピー、CPU 退避後の再試行、課金失敗時の登録の巻戻しを確認する。
  [Python 起動計測](../../userland/personality/linux/tests/integration/cli_bench/python-rmap.md) に共有供給での全走査削減の結果を記録した。

### 検証の境界

[特権命令試験](x86/run.sh)は独立したMultiboot用プログラムを作り、QEMUのTCGで実行する。
実際の統合では4段ページング、NX有効、PCID 0、各空間に共通のカーネル上位写像を前提とする。
CPU間の遅延・旧世代の応答はホスト上で順序を制御して試験した。起動時のRAM列挙と例外入口はPhase 5で確認した。
Ring 3からのSYSCALL命令による遷移はPhase 6、CPU間のIPI送信と変換の無効化はPhase 7で確認した。
WPによる証明は選択した関数の契約に限る。木全体の更新、リストの排他、TLBの実際の作用には試験を使う。

## Phase 3のIPC・イベント・同期

TaskをまたぐFDの公開と待機の完了を一度に確定し、CPUの実行権と矛盾させないためにカーネルが担当する。
サービスの処理内容やファイル名は扱わない。

### 呼出しと回収

- 初期化時にlock_initへ現在の実行文脈を返す関数を渡す。ホスト試験ではスレッド固有領域を使う。
  カーネルではGSからCPU固有領域を参照する。ロック中は移動しない。IRQ前半は通常ロックを取らない。
- 呼出側は対象を保持し、操作権をfd_acquireで確認する。FD転送や返信先のFD予約は編集区間で行う。
  端点、ストリーム、futex領域はC側で個別に排他する。
- 同期callの待機中は出力を固定する。受信と通知取得は条件の検査と待機登録を同じ端点ロック内で行う。
  IPC_WAITINGを返したら起床後に再試行する。reply_receiveのIPC_REPLIEDが立ったら
  受信だけを再試行する。未配送で中止した要求はipc_discardで取り出し、端点の外でcap_dropする。
  終了時もThread回収前に同じ手順を踏む。配送済みのFDは受取側に残る。
- 端点の最終参照を返したら対の寿命を保護し、ipc_shutdownで両方向を閉じる。
  両端をそれぞれipc_drainし、取り出した参照を排他外で返す。残る返信FD・待機者・監視がなくなり、
  両側が最終参照を返すとipc_reapが対を一括で回収する。Pipeは片側ずつio_closeし、
  両端が閉じて待機者がいなくなってからio_reapする。
- 通知関数がある場合は完了側がBlockedを起床する。未登録ならsource_readyで候補を受け取る。退避中なら元CPUのsched_savedが
  起床を担当する。呼出側は登録から撤去までの対象寿命を守り、Threadの退避・終了・再登録と
  完了処理を直列化する。待機期限とTimerの期限列は同じ時計基準で管理する。
- futexは書込み可能な語を固定し、同一ページの別名を同じ領域の同じキーへ解決する。
  キー記録は呼出側が用意し、最後の利用後にfutex_unbindする。待機の完了を回収するまで領域を保持する。
  PIの所有者番号はThreadの生存中に固定する。依存関係を変更する前に実行中の所有者の時間を精算する。
  依存先の探索は32段まで。循環、33段目、非所有者からの解放、利用側による語の書換えを試験した。

WPの対象は各関数の逐次的な契約に限る。返信と期限の競合、登録直前の通知、PIの多段伝播、
FD予約の巻戻しはホスト上の試験で確認した。Phase 4でシステムコールのレジスタ入力とユーザー領域の固定を接続した。

<a id="phase4"></a>
## Phase 4のシステムコール境界

Task間で共有するFDの権限と出力先の物理ページは、呼出元が変更できる情報だけでは保護できない。
カーネルが対象を保持し、入力の複製と出力の固定を終えてから操作を確定する。ページ固定は
Phase 2のCのVM処理と共有し、Zigは保存済みレジスタと公開構造体の配置を扱う。

### ABIの使い方

操作番号の重複管理を解消するため、[calls.def](../../abi/include/pacha/calls.def)から
公開名とカーネル側の検査表を同時に作る。たとえばipc.sendはPACHA_SYS_IPCとPACHA_IPC_SENDを使う。
入力と出力の列は構造体名のpacha_に続く部分で、noneは領域なし、bytesはバイト列を表す。
listは入れ子の配列を指定する。公開レコードを追加するときは同じディレクトリのlayout.defで寸法を宣言する。
既存のサーバーとライブラリは移行時にこのヘッダーから一括再ビルドする。旧番号との混在はできない。

通常の要求は指定型の正確な長さで渡す。出力容量が小さければLIMITを返す。
memory.mapは要素数分の64ビット番地、thread.sched_getは結果の後ろにCPU集合を返す。
pager.attachのcookieは呼出元が接続を識別するための値で、pager.receiveでそのまま返す。
生成時の権限は明示指定する。Task用の初期FD列でsourceが−1なら子自身を指す。
thread.createは開始権を含める。CPU集合の長さは呼出元と同じで、1回の上限は16語。
期限0の受信・通知・購読は成立しなければAGAIN、待機を伴うcallの期限切れはTIMEOUTになる。

### 実装の接続状況

14入口103操作すべての検査表がある。下表の件数はコアで処理する経路がある操作を数えた。
コアの89操作とx86_64で処理する14操作を合わせ、103操作に処理経路がある。
全引数の組合せを実行した件数や、実機で成功した件数を意味しない。

| 入口 | コア接続 | 実行環境に渡す処理・制約 |
|---|---:|---|
| factory | 3/3 | 子の委譲・内訳・失効 |
| fd | 6/6 | 番号の自動拡張は行わずtableで明示的に拡張 |
| io | 4/4 | Pipe・Event・Timerを接続。直列出力は実行環境で処理 |
| job | 3/3 | 階層作成、直下の状態照会、一括終了とEXITED通知 |
| task | 5/8 | replaceの確定、signalの配送、barrierの同期はx86_64で処理 |
| thread | 9/15 | enter、tls、yield、signal、signal_state、signal_deferはx86_64で処理。保存文脈の操作は新規または停止中のBlockedが対象 |
| wait | 6/6 | onceは再走査、bindは通知元から準備完了列へ直接登録 |
| ipc | 9/9 | 即値送信・返信も通常と同じ権限検査を通る |
| futex | 6/6 | updateは比較交換。PIの番号は入口側のThread識別値と照合 |
| memory | 11/11 | keyは保護キーの変更、adviseは私有内容の再生成、write_mappedは書込み可能な共有写像の有無の照会 |
| pager | 8/8 | receiveの保留は要求生成後に再検査する |
| device | 13/13 | 列挙、取得、照会、設定読取り・ポート操作、MMIO、DMAバッファ・pool・写像・切替、IRQの取得・配送・確認、停止 |
| time | 4/5 | pageと実時計はx86_64で処理。タイマーの内部期限は単調時刻 |
| system | 2/6 | info・usageはコア。random、log_write、log_read、shutdownはx86_64で処理 |

実行環境の関数が未登録なら、検査を通過した未接続の要求はIOで失敗する。
system.log_readは試験専用の関数を接続し、短い出力で残りの領域が変化しないことを確認した。

### 統合時の責任と試験

- sys_initでVMとスケジューラを登録する。期限列はsched_initでCPUごとに用意する。ゼロ初期化したsys_contextをThreadごとに保持し、
  呼出元、識別値、現在時刻、重み上限を実行環境が設定する。TaskとFD表の寿命、関連するVM、
  管理用Slabと回収の排他は呼出側が管理する。
- SYS_PENDING、SYS_EXITED、SYS_RESTORED、SYS_RELOCKは内部結果。SYS_RELOCKなら参加を解いて編集区間で再検査する。保留中は入力を読み直さず、
  通知または期限の到来時に時刻を更新してsys_resumeを通す。休眠済みなら起床と再選択の後に結果を回収する。
  復帰しない終了時はsys_abortで固定を解除し、退避完了後にsys_collectで回収を進める。
- Event の全量消費と 1 件消費、短いバッファでの残数保持を検査する。Pipe の未読データと対端切断、IPC 端点の切断を単発待機と永続購読の両方で確認する。
- 永続購読で33件の分割取得、FD再利用、課金失敗、LT・ET・ONESHOT、排他通知、複数待機と取消を検査する。別スレッドからの通知とnextの競合も300回検査する。
- 全103操作で長さ異常と主対象の有無の誤りを検査した。通常経路では実際のVMページを使い、
  出力の2ページ目の固定失敗後も要求が残ること、返信後の受信期限切れで結果ビットが残ること、
  生成失敗後にFDと課金が戻ること、終了する待機者の参照が回収まで残ることを確認した。
- Phase 4までのQEMUの試験対象はページテーブル操作。複数CPUからの同時システムコールはPhase 7で検査する。

## Phase 5　x86_64単体起動

[起動試験](boot/run.py)を `kernel/` で `tests/boot/run.py` として実行する。
Ring 3試験版と例外試験版をビルドし、それぞれ専用の16 MiB FATイメージから起動する。
シリアル出力とレジスタは `.artifacts/phase9/` の `*.log` と `*.regs` に保存する。

| QEMU TCG | 確認結果 |
|---|---|
| 256 MiB・max、512 MiB・qemu64 | バナーからCPU、メモリ、時計、PCI、SMPの順で初期化を確認し、初期Taskへ移行 |
| max,-nx | BootでNX非対応を報告して停止 |
| 256 MiB・max・例外試験版 | IST4でのINT3から復帰。未割当ページへの書込みを再実行し、VM解放後に空きページ数が復元。続く読取り専用領域への書込みで #PF（エラー3）を記録して停止 |

QEMU側からレジスタとページ表を読み、GDT・IDT・TR、NX・WP、コードとデータの権限、
直結写像からのカーネル像の除外、スタック直下の未マップ領域を確認する。
Ring 3試験版では予期しないカーネル例外をpanicで停止する。試験版でのみ、対象命令とアドレス、
エラーが一致したページフォルトをCの `space_fault` で処理する。

初期Taskの生成前に起動CPUが物理RAMの管理と特権レジスタの設定を引き受ける。
4段ページ表を使い、物理マップは最大1024件を値で保持する。最大領域から初期ページ表を取り、残りと
他の利用可能領域に個別のBuddyを置く。管理配列と予約領域は割当対象から外す。`boot_capacity` について、管理配列とページが
範囲に収まり、さらに1ページ増やすと収まらないことをWPで証明した。
例外試験版ではPITによる較正とIOAPIC経由のIRQ0配送も確認する。

[ログの時刻](../platform/log.zig)はホストでミリ秒の繰上がり、秒の桁増加、最大値を確認する。
QEMUではバナーが一度だけ緑で表示され、較正前の時刻が0であり、PITの割込み到達時には
時刻が進んでいることを検査する。panicでは原因、レジスタ、停止行を順に照合する。

## 初期サービスと実行環境の統合試験

- [通常起動](boot/native.py)では1・2・4 CPUでbootstrapがrootを起動し、rootがlogdの準備を待つ。
  [障害試験](../../userland/root/tests/boot.py)はログIPCの返信、準備期限と連動再起動を検査する。
  電源試験は専用のRing 3プログラムから行い、QMPのguest-shutdownとguest-resetを区別する。
- [Ring 3](../../userland/boot_smoke/runtime.c)では番号2と64の同時保留、同一番号の重複拒否、マスク解除、停止中の返信待ちの取消、
  UD2からの復帰、配送世代とIOPLの改変拒否を確認する。時計ページへの書込み権要求、
  RTCと絶対タイマー、RDSEEDとRDRANDの有無の4通り、起動ログの分割読取りと色指定の除外、
  ユーザーが書き込んだ各バイトの一致、ログのカーソルと空読み、
  電源FDの取り違えも検査する。乱数取得は4,099バイトの両端と、取得できない場合の出力不変を照合する。
  [時計](x86/clock.c)と[ログ](x86/log.c)のホスト試験では日付と割込み期限の境界、リングの折返し、
  改行途中でのUART停止と再開、連続停止後も読み出せることを確認する。
  8042が列挙された場合は状態読取りとコマンド書込み拒否も検査する。
- [ホスト側の8042試験](device.c)はFADTの有無に依存しない。排他取得と解放、
  0x60と0x64の1バイト読取り、隣接ポート・書込み・複数バイト・PCI設定アクセスの拒否を確認する。
- 最後に別Threadを実行させてexecする。不正な初期フラグでは元の空間を維持し、
  確定後はTaskとThreadのID、兄弟の取消、CLOEXECと準備FDの閉鎖、別スタックへの切替を照合する。
- [物理メモリ試験](memory.c)で重複登録の拒否、穴の物理番地の拒否、別領域への割当と
  返却後に領域をまたいだブロックを取得できないことを確認する。

QEMU TCGで追加のAMD PCIe試験を含む回帰37構成、通常起動3構成、電源操作2構成の計42構成が成功した。
ホストのCコア試験はASan・UBSanと、別の実行ファイルでTSanを通過した。x86の時計、ログ、BAR、PCI隔離、
IOMMUキューとVT-dの配線のホスト試験はASan・UBSanでも確認した。Cコアのホスト試験はGCCとClangの `-O3` でも各20回通過した。

### 複数CPUでの連続試験

`kernel/` で [stress.py](boot/stress.py) を実行する。各CPUに一つ子Taskを置き、256往復ごとに作り直す。
毎回FDの複製・Eventへの加算・close・IPCの往復を行い、16往復ごとに2 MiB境界をまたぐ2ページを
再配置してゼロ初期化を確認する。親はCPU別の通番、Event合計とCOWの分離を照合する。
終了時にThreadの終了結果、各CPUの参加、空きページ数と課金の回収を検査する。

```sh
python3 -Bu tests/boot/stress.py --rounds 131072
python3 -Bu tests/boot/stress.py --rounds 1048576 --cpus 8
```

1・2・4・8 CPUで各CPU 131,072往復、計1,966,080往復と子Task 7,680個の生成・回収を確認した。
8 CPUの単一起動では計8,388,608往復と子Task 32,768個の生成・回収を確認した。
端数のある257往復を3・5・6・7 CPUでも実行し、1往復と16,385往復を1〜8 CPUの各構成で確認した。
連続試験は子Threadの正常終了が新たに一行確定するたびに30秒の期限を更新する。
過去の成功記録や別の出力では更新しない。

### 物理メモリの容量と上位アドレス

`kernel/` で `python3 -Bu tests/boot/memory.py` を実行する。[追加試験](boot/memory.py)は通常の42構成と別に実行した。

| RAM | CPUと装置 | 確認した内容 |
|---|---|---|
| 128・160 MiB | 1 CPU、4 CPUのAMD-Vi | 初期資源の割当、Ring 3実行、全Taskの終了と回収 |
| 1 GiB | qemu64、8 CPU、VT-d | FXSAVEと遠隔起床、装置の割込み、DMA停止 |
| 6 GiB | 4 CPU | 物理メモリの複数領域を登録した状態での起動と回収 |
| 8 GiB | 4 CPUのVT-dとAMD-Vi、2 CPUのAMD-Vi PCIe | CR3、VT-dのルート表またはAMD-Viの装置表、転送した物理ページの少なくとも一枚がそれぞれ4 GiB以上になることを確認 |

8 GiB構成ではゲストが報告したCR3を各CPUのレジスタと照合する。IOMMUの基点はレジスタから読み、
装置別の下位表は実際の配置に従ってたどる。初回の4ページは全件を転送トレースと突き合わせる。
同じIOVAを再利用した後も含め、EDUの転送で実際に使った物理ページを `*.dma.json` の `direction.transferred` に記録する。
最後のPCIe構成には `CAPOS_QEMU_AMD_PCIE` を指定する。試験に使う物理番地の条件はこの構成での判定用で、実機の起動条件には含まれない。

`python3 -Bu tests/boot/memory.py --combined` は8 CPUの各CPUで8,193往復した後、同じ起動中に装置の委譲と回収を行う。
512 MiBではVT-dとAMD-Viでの2装置同時転送、VT-dの48ビット変換を検査する。
8 GiBではQ35の低位RAMを256 MiBに設定し、VT-dと追加のAMD-Vi PCIe構成でNVMeを使う。
このときもEDUの上位物理番地への転送をトレースで確認する。使用可能な低位RAMが多いと、
IPC終了後に戻った低位の空きだけで全転送が完了する場合がある。

## Phase 6　ユーザー空間実行

`kernel/` で `tests/boot/run.py` を実行する。Ring 3試験版の全構成で
[初期プログラム](../../userland/boot_smoke/main.c)を実行した。maxではXSAVE、qemu64ではFXSAVEを使用した。

- カーネルは初期Taskに自己FD 0と最初のThreadを渡す。初期プログラムは既存ABIで
  匿名領域とIPCペアを作り、Taskを複製して子のThreadを開始する。終了待ちにはWAIT_ONCEを使う。
- 親のCALLと子のREPLYを8往復する。要求と返信の値、
  CSの特権レベル、R12・XMM15、FS/GS経由の値、同一仮想番地のCOW分離を照合する。
- 同一TaskのThreadがCALLして親が受信した後、返信先の固定中はunmapがBUSYになる。
  別Threadからkillすると結果がCANCELLEDになり、固定が解けてprotectが成功する。
- 読取り専用にしたページに別Threadが書き込む。QEMU試験で #PF のエラー7、命令範囲、
  CR2と終了したThreadのIDを照合する。親は元の値を確認し、unmapと期限付きsleepを完了する。
  全Task回収後のBuddy空きページ数とCR3は初期Task生成前に戻る。
- IOPL指定と範囲外RIPはcontext操作で拒否される。WPで有効な文脈のRIP・RSP・FS/GSの範囲、
  IOPL 0とIF有効を確認した。アセンブリとCPUの挙動はQEMU試験で確認した。

### シグナルによる待機取消の制御

- [Ring 3 試験](../../userland/boot_smoke/runtime.c) で、親が返信権を受け取ってから子を停止し、Task 宛てに信号を送った。既定では CALL が CANCELLED、IPC 保留時は返信データと信号値の両方を確認した。未定義ビットの指定は INVALID となり、直前の保留設定を維持した。TCG の max・qemu64 の各 1・2・4 CPU と max,-fsgsbase の 2 CPU で通過した。
- [Linux の待機試験](../../userland/personality/linux/tests/integration/signal_wait.c) は周期的な SIGALRM と Supervisor への getppid 2,000 回を重ね、応答と信号配送を確認した。FUTEX_WAIT、FUTEX_WAIT_BITSET、poll の各待機で EINTR とハンドラ実行を確認した。待機直前の特定の命令境界への割り込みは強制していない。
- KVM の host・host,-fsgsbase で CLI 試験を各 31 件実行し、終了時のページ回収を確認した。実機は未検証。[性能測定](../../userland/native/tests/primitives/README.md) は FSGSBASE 有効時の値。

### FSGSBASE

- [例外復帰試験](../../userland/boot_smoke/runtime.c) で非正準 GS を拒否した後に同じフレームで正常復帰した。対応 CPU では FS に上位正準範囲の先頭、GS に末尾を設定して例外を発生させ、復帰後に両基底を照合した。TCG の max と qemu64 で各 1・2・4 CPU、max,-fsgsbase で 2 CPU を確認した。
- [Linux CLI 試験](../../userland/personality/linux/tests/integration/cli_test.py) は KVM の host と host,-fsgsbase で各 30 件通過。[専用試験](../../userland/personality/linux/tests/integration/fsgsbase.c) でゲストの FS 変更と復帰、GS を 0 にした子の終了値、非対応 CPU の代替経路を検査した。実機と、対応状況の異なる CPU が混在する環境は未検証。
- [性能測定](../../userland/native/tests/primitives/README.md) は同一構成で変更前後を各 3 回起動した。

### PagerとTaskのメモリバリア

- [Ring 3試験](../../userland/boot_smoke/pager.c)で、要求を受信してから別Threadが供給した値を
  欠落時の命令で読み取る。供給失敗では配送入口のないThreadがFAULTで終了する。
  入口があれば例外番号14、元の障害番地、読取りエラー4を検査する。ハンドラが匿名写像に置き換えて
  復帰した後、同じ命令で0を読み取る。待機中の強制終了ではCANCELLEDを確認する。
  匿名写像への差し替えでは、旧要求に応答する前に読取りが完了する。
- 例外待ちの記録はThreadが所有し、編集区間で要求から外して直接通知する。
  ホスト試験では2 MiBの圧縮領域の末尾で、退避前の切断による完了も確認する。
  syscallのユーザー領域固定中に欠落した場合は引き続きAGAINを返す。
- [SMP試験](../../userland/boot_smoke/smp.c)で別CPU上の子Taskに対するbarrierの成功、
  CONTROLのないFDでのDENIED、範囲の桁あふれでのINVALIDを照合する。
- zig build test core kernel、ASan・UBSan、QEMU TCGの標準36構成と追加のAMD PCIe構成が成功した。
  通常起動の追加確認では3・8・16 CPUでも初期サービスのIPC応答を受け取った。16 CPUのRing 3試験は
  max、qemu64とVT-d、maxとAMD-Viの各構成で実行した。実機での確認は含まない。

### 実行権と寿命

[SYSCALL入口](../platform/x86_64/entry.S)は割込み禁止で実行CPUのカーネルスタックに切り替える。
[実行環境](../platform/x86_64/user.c)は[参加条件](../../pacha_docs/kernel/smp.md#並行実行と資源の寿命)を満たす間だけ元のCR3を維持する。
同じThreadへの直帰では、汎用レジスタのみで動作するカーネルがSIMDとTLSを保持する。
SYSRETQの復帰先とフラグには検査済みのRIP・RFLAGSを使う。単一ステップ時はIRETQを使う。
SYSCALLの継続に必要な文脈と拡張状態はThread生成時にFactoryへ課金し、待機中も保持する。
結果待ちのThreadはPARKで実行権を返す。起床後はスケジューラが選んだThreadだけが
sys_resumeを実行し、検査済みの文脈にIRETQで戻る。終了時は待機と固定を取り消し、
最後の参照が外れてから実行領域を返す。ユーザーABIの番号とレイアウトは変更していない。

拡張状態はx87・SSEと対応CPUのAVXまでを有効にし、レジスタ試験ではXMMを照合した。

直帰導入後、QEMU の max・qemu64 で各 1・2・4 CPU、max で 2 CPU の INTx と 4 CPU の計 16,384 往復を確認した。
ホストの test、ASan・UBSan、KVM の CLI 統合試験 29 件も通過した。
[ネイティブ計測](../../userland/native/tests/primitives/README.md#サービスのない最小ゲスト) は KVM の値で、実機と AVX 上位レーンの保持は未検証。

[単一端点の待機](syscall.c) で登録と通知を300回競合させ、期限切れ、取消、別番号の閉鎖、監視番号の置換、メッセージ受信可能と相手の切断を確認した。
短い返信待ちの導入後は 2・4・8 CPU で各 CPU 4,096 往復、8 CPU は 2 回連続で通過した。
8 CPU の初回は最後の子Taskと8本のThreadが同時に使うFD枠が足りず、Thread作成が LIMIT になったため、試験側が必要数を事前に確保するようにした。
起動試験は max と qemu64 の各 1・2・4 CPU に加えて 2 CPU の INTx と起動時の例外試験を実行した。

## Phase 7　SMP・割込み・クロック

[SMP同期設計](../../pacha_docs/kernel/smp.md)に保護範囲と取得順を記載した。
QEMU TCGのq35で[ユーザー空間の試験](../../userland/boot_smoke/smp.c)を実行した。
Ring 3試験版は1・2・4 CPUでmaxとqemu64の計6構成に、APIC IDが0・1・2・4の4 CPUを加える。
NX非対応と例外試験版も含む9構成が成功した。4 CPUのRing 3試験版は2種類のCPUモデルを交互に12回連続で確認した。
追加で3・8 CPU、TCGの単一ホストスレッドでの4 CPUも確認した。通信試験に使うCPUは最大4個。
全CPUで起動・停止とレジスタを検査する。

| 対象 | 合格条件 |
|---|---|
| ACPI・AP起動 | ホストでRSDT・XSDT、破損・重複・範囲外を検査。起動時にMADTとMP応答を照合し、例外試験版でPITの外部割込みをIOAPIC経由で受信する |
| CPU固有状態 | QMPから全CPUのレジスタと物理ページ表を読み、GDT、TSS、RSP0、ISTが独立し、APICの写像がUC・RW・NX・Supervisorであることを検査する |
| プリエンプション | 同一CPUに固定した2本がシステムコールなしのループで計8回交代する。RCX・R11・XMM15とFS/GSの値、タイマーによる再選択を確認する |
| 期限・取消 | 同じThreadで配送後の返信FDのclose、未配送CALLの期限切れ、通知取得を順に行い、結果と配送フラグを照合する |
| タイマーFD・遠隔終了 | CPU 1が作成したタイマーをCPU 0で設定する。CPU 1で満了した通知をCPU 0で受け取り、システムコールを呼ばずにループしているCPU 1のThreadを終了させる |
| 移動・遠隔起床 | 返信待ち中に許可CPUを変更し、同一ThreadがCPU 0・1間を8回移動する。CPUIDのAPIC IDとTLSの値を照合する |
| CPU間IPC | 異なるTask間で1組、4 CPUでは2組が同時に32往復し、最後にFDを転送して権限を縮小する。使用する各CPUで並行IPCの実行を確認する |
| 共有VM | 遠隔CPUが変換を保持する番地を8回移動・再配置し、別番地に残した元ページと新ページを照合する。別TaskがFDを閉じた共有写像を片方から部分破棄し、隣のページが残ることを確認する |
| 終了 | 意図したユーザー書込み違反が1件だけ発生する。終了後に全CPUがカーネルCR3で停止し、Factoryの課金・予約・委譲とBuddyの空きページ数が初期状態に戻る |

シリアルの `CPU N events` は実行した経路のビット集合。下位から順にユーザー実行、タイマーによる再選択、
遠隔起床、再選択IPI受信、TLB退去要求、CPU間移動、並行IPC、TLB用IPI受信、タイマーFDの満了を示す。
起動が時間切れになった場合も、QEMUが応答すればCPUごとのレジスタを残す。
実機、x2APIC、CPUホットプラグ、既存サーバーとの統合は検証範囲外。

## Phase 8　デバイス管理

[委譲と回収の設計](../../pacha_docs/kernel/device.md)に従い、[ドライバ試験](../../userland/boot_smoke/device.c)をRing 3の別Taskで実行する。
QEMU 8.2.2 TCGの起動試験は従来の9構成に以下の12構成を加える。ゲストの検査結果に加え、
`.artifacts/phase9/*.trace` の装置側の記録とQMPで読み取ったレジスタ、物理メモリを照合する。

| 構成 | 合格条件 |
|---|---|
| Q35、1・2・4 CPU | EDUのINTxを通知で受ける。強制終了、再取得、明示的な停止の両方を実行する。IPC中、MMIOだけが残る間、IRQ使用中は別の所有者を作れない |
| Q35、VT-d、1・2・4 CPU | INTxに加えEDUのMSI、e1000eのMSI-X項目1を個別のドライバで受信する。各経路を一時停止して再開する。バスマスタの許可はMSI・MSI-XとDMAの両方の状態に従う |
| i440fx、2 CPU | MCFGがない構成でPCI機能を列挙できる |
| Q35、2 CPU、割込み再マッピング無効またはDMA変換無効の2構成 | 各構成でMSIとMSI-Xの取得を拒否し、INTxを配送する |
| Q35、2 CPU、PCIeブリッジ | バス1のe1000eを取得し、拡張設定空間を読み、解放する |
| Q35、2 CPU、共有線 | 同一のGSIに接続したEDUとe1000eのINTx取得を拒否する |
| Q35、2 CPU、EDUなし | e1000eを列挙する。カーネルによるBARの確認とデコードの復元後、試験プログラムがNICを取得しないことを確認する |

- EDUを追加するQ35試験では、pci-testdevの4 GiBより高い64ビットBARを読み戻す。8 MiBの末尾ページと直後のページを区別する。
- 親がドライバのTaskのFDを保持したまま同じ装置を再取得し、終了結果の照会は成功し、旧アドレス空間の照会は `CLOSED` になることを確認する。ホストではCPU退去中の回収を拒否することも検査する。
- カーネル側のECAM・VT-dはSupervisor・UC・RW・NX。終了時にMSI-Xの一時窓と各装置のデコードが無効で、VT-d有効時は全512語のDMAルートがゼロであることを検査する。
- ホストでは2万回の割込み加算と確認を競合させる。別の2万回はcloseと競合させ、最後の参照と保留通知を検査する。マスク、再開、停止の各失敗も注入する。ASan・UBSanとTSanは別の実行ファイルで確認する。
- WPは `device_contains` の範囲包含と桁あふれ、`irq_increment` の上限到達、`irq_remaining` の過剰確認拒否と残件数を検査する。原子操作、実際の割込み順序、実機のDMA隔離は証明範囲外。

## Phase 9　IOMMUとDMA

[装置の状態と権限](../../pacha_docs/kernel/device.md#dma)を、ホストの失敗注入、Ring 3の転送、QEMU側の検査の三つで照合した。
[起動スクリプト](boot/run.py)は標準36構成。追加のAMD-Vi二次バス試験を含めた37構成で確認した。
実行ファイルの選択方法は[ビルドガイド](../../pacha_docs/build.md)を参照。

| 構成 | 照合する内容 |
|---|---|
| VT-d 39ビット・48ビット、AMD-Vi | [EDU](https://www.qemu.org/docs/master/specs/edu.html)で独立した2ページを跨ぐ128バイトを往復。方向別の権限、書込み範囲、IRQの一時停止中にDMAが維持されることを検査 |
| VT-d・AMD-ViでMSIを使用 | DMA停止後、撤去済みのIOVAへ書込みを要求。VT-dは要求元・原因・範囲、AMD-Viは4バイト刻みの全32アドレスと撤去前後の内容を照合。別のページで同じIOVAを使い直して新しいページへの到達を確認 |
| EDU 2台、4 CPU | 同じIOVAを同時使用。ドメイン、表、物理ページが異なることを確認。片方の装置だけ90回停止・再開し、キューを折り返してもう一方の内容も照合 |
| VT-dで排出機能なし、AMD-Viで割込み再マッピングなし | DMA権を付与しない。VT-dの排出機能だけがない場合にはMSIとMSI-Xも確認 |
| PCIeルートポートとe1000e | ACSありでMSI-Xを配送、ACSなしではDMAとMSI-Xを拒否。バス1での設定空間読取りと回収は両方で確認 |
| [QEMU NVMe](https://www.qemu.org/docs/master/system/devices/nvme.html) | 媒体なしでIdentify Controllerを発行。送信キュー、完了キュー、応答の3ページの変換とシリアル番号を確認。VT-dは直結ポート、AMD-Viはルートバスと直結ポートで実行 |
| PITなし、2 CPU、VT-d | ACPI PMタイマーで較正し、プリエンプション、IPC、DMA、終了時の回収まで実行 |

[QEMU 8.2.2のAMD-Vi](https://github.com/qemu/qemu/blob/v8.2.2/hw/i386/amd_iommu.c#L1398-L1415)では、ファームウェアがバス番号を割り当てる前の要求元が残る。
試験時に二次バスのNVMeが `00:00.0` で転送を要求し、管理コマンドが時間切れになった。
追加の `amd-pcie` 構成はQEMU 11.1.2の `dma-remap=on` で実行し、`01:00.0` の転送を確認した。

- [ゲストの転送試験](../../userland/boot_smoke/dma.c)は装置の完了に加え、読取り専用ページの内容が変わらないことを確認する。EDUへの要求が残るドライバを強制終了し、次の取得者が内部要求の終了を確認してから再開する。
- AMD-ViはEDUのMSIとe1000eのMSI-Xを配送し、装置別の割込み表に重なりがないこと、設定した項目とベクタ、配送トレースを照合する。
- [ゲスト外の検査](boot/devices.py)では、転送中にQMPで停止して中間表と葉を読み、権限列 `[1, 1, 2, 2]` と装置が使用した物理アドレスを照合する。終了時はバスマスタ、デコード、VT-dのルートまたはAMD-ViのDTE、キュー完了、空きページ数を確認する。
- 追加で4 CPUの通常配置と不連続APIC IDを交互に各IOMMUで4回、qemu64の1・2・4・8 CPUを各IOMMUで1回ずつ、計16回実行した。
- [ACPI記録](firmware.zig)で複数のDRHD、別ユニットのRMRR、新旧IVHD、IOAPIC、別名範囲の扱いを確認した。合成入力では複数IOAPICと要求元の対応、不明な担当、ID重複、範囲外のバスを検査した。[PCI設定](x86/pci_isolation.c)と[BAR](x86/pci_bar.c)の模擬試験では複合機能の排他、ACSの読戻し失敗、使用中の拡張機能、MSIの配置、64ビットBARの復元失敗を検査する。
- [VT-d配線試験](x86/remap.c)は2基のレジスタ応答を模擬し、2装置でそれぞれDMAとINTxを別のユニットに割り当てる。担当不明の入力、割込み表の差替え、互換形式の再有効化を拒否し、他方の経路は使えることを確認した。
- [ホストの装置試験](device.c)は部分的な固定の巻戻し、権限縮小、IOVA再利用、停止失敗後のclose、停止再試行中の隔離、操作番号の枯渇を確認する。[キュー試験](x86/iommu.c)はHeadと完了語を別々に進め、古い完了、応答遅延、レジスタ異常、2 MiB境界、二次バスの表の初期化、同じ操作番号を持つ2基の完了順が逆転した場合の独立性を検査する。
- WPの追加対象は `dma_fits`、`dma_permitted`、`dma_confirmed`、`dma_reserve`、`page_pin_dma`、`page_cpu_pinned`。ハードウェア自体の排出順序や並行実行全体は証明範囲外。実機の起動、CPUID.15hの実測較正、装置固有のリセットは未確認。
