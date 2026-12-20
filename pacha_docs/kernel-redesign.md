# FDを維持するカーネル再設計案

旧中核の削除前に作成した比較資料。最新の[構造と新ABI](kernel-structure.md#abi)を参照。実装合計30,000行未満を採否条件にする。最初に決めるのは、機能を増やしたときにどこまで変更が伝わるか。

## 何が実装を大きくするか

次の積は、各組み合わせを個別実装したときの分岐や検証の候補数を表す。LOCの予測式ではない。実行時の個数と実装上の種類数を区別する。FDが百万個でも表操作は一組で済む。一方、FDが一つでも、別CPUの待機・転送・終了が競合すれば複数の順序を扱う必要がある。

| 増える組み合わせ | 一か所に閉じる判断 | 追加時に変更してはいけない場所 |
|---|---|---|
| 資源種 × dup・転送・fork・close・exec | FD表は権限と参照を扱う。資源側は複製可否と最後の回収条件を持つ | 新しい待機可能資源に対してforkやexecの走査 |
| 待機元 × 通知・期限・割込・取消・終了 | 完了権を一度だけ取得する。待機元は成立判定と結果の確定を担当 | 新しい待機元に対してタイムアウト処理とスケジューラ |
| 起床元 × CPU配置 × 直接切替・通常切替 | 実行権の受渡しを一つの遷移にする。直接切替は候補CPUへの提案 | 新しいIPC操作に対してCPU移動や退避処理 |
| VM操作 × 匿名・COW・pager・MMIO × 失敗位置 | 区間の変更計画、資源予約、公開、旧ページ回収を分離 | 新しいbackingに対して区間分割・結合アルゴリズム |
| 解放契機 × CPU・DMA・IPCの残存参照 | 到達不能化と物理回収を分離。各利用者が自分の参照を返す | 新しい解放契機に対してIOMMUやTLBの停止手順 |
| 操作 × C・Zig・LPR・アセンブリ | 公開Cヘッダーに番号、引数、結果を定義。Zigは直接取り込む | 通常操作の追加に対して全入口の番号表やLPRの共通復帰処理 |

**最も先に試すのは待機完了とCPU実行権の境界。** 両方が「起こす」を所有すると、IRQ、IPC、futexの各経路が実行中・退避中・休眠中を判断することになる。次にVMとDMAの回収を試す。どちらも、局所の関数を短くしても別の経路に処理が漏れやすい。

## FDを一つの名前空間として残す

ネイティブFDがTask内のcapabilityを指す。別の整数handle表は作らない。Linuxの番号割当やサービス内のファイル状態は各所有者に残す。FDを廃止しても、委譲可能な権限、参照、失効、再利用の隔離を提供するなら同等の仕組みが要る。FD固有のコストは最小空き番号の探索、指定番号への置換、記述子フラグや継承規則など。これらが全体を支配するという根拠はない。

| 状態 | 正本 | 更新する契機 |
|---|---|---|
| 番号、権限、記述子フラグ、スロット世代 | FD表のエントリ | install、replace、close、権限変更 |
| 共有状態、参照、失効 | 参照先オブジェクト | 利用、委譲、revoke、最後の参照返却 |
| 監視先 | 購読レコード | 登録、解除、失効。表の識別子・番号・世代を照合 |
| 今回の待機結果 | スレッドの待機レコード | 待機ごとに新しいトークンを発行し、一つの完了だけを採用 |
| キュー所属と実行CPU | スケジューラ | 実行権の取得、退避完了、移動 |

オブジェクトの世代だけでは、同じオブジェクトへの再dupを検出できない。表全体の変更番号だけでは無関係なFDの変更で全購読の再確認が必要になる。そこでスロット世代を使う。表の再生成には別の識別子が要る。世代の巻き戻しを禁止し、上限では再利用を止める。close自体は可能に保つ。

### 設計を壊しやすい例

CPU 0がFD 7を監視し、CPU 1が同じオブジェクトをFD 7へ再dupし、同時にIRQと期限が到着する場合を考える。

1. 登録時に表と対象を保持し、スロットの識別情報と待機トークンを保存する。成立確認と登録の間の通知を落とさないよう、通知側と同期して登録後に再確認する。
2. 置換側は参照と必要な格納先を予約する。失敗時は旧FDも購読も維持する。成功時は表の排他下で旧購読を失効させ、新世代を公開する。待機中なら取消候補も発行する。
3. 通知側は表の照合から完了権取得まで置換と直列化する。先に完了した結果は保持した旧対象に属する。置換が先なら旧通知は新しいFDに届かない。期限と取消も同じトークンを競う。敗者は結果を書かない。
4. 完了が休眠確定より早ければ休眠しない。退避中なら起床保留を記録し、退避完了側が処理する。休眠済みなら一度だけ実行可能にする。CPUごとのキュー操作はこの段階だけで行う。
5. 解除済みの購読を通知側が参照し終えるまで回収しない。IRQ中はブロックせず、必要なら保持済みの識別情報を渡して後段で処理する。ユーザーへの書き戻し失敗でイベントを消費するかは操作ごとに規定する。

これは必要な順序の案。実際のロック順、メモリ順序、取消処理の進行保証は未検証。キューに積む前に通知が消えるケースと、退避完了より先に別CPUが実行を始めるケースを反例としてテストする。

### 共通化する範囲

- waitは完了権と休眠だけを管理する。futexの比較と登録、IPCの返信権消費、pipeの書込み可能バイト数は資源側に残す。勝者確定前の不可逆な消費を禁止する。
- FDを閉じても既存mappingやDMAが直ちに消えるとは限らない。新規取得を止め、CPUの古い変換、デバイスの進行中アクセス、保持中の参照がそれぞれ解消した後にページを返す。停止失敗時は再試行の所有者と保持資源を記録する。
- VMでは公開前の失敗なら予約だけを戻す。公開後の無効化と回収は完了まで追跡する。全操作を一つの汎用トランザクション言語にしない。
- 待機先がN個なら登録には最大N件必要。全解除をIRQ内で行う設計は避ける。永続購読は毎回の再登録を減らす代わりに逆引きと失効処理を増やす。通常待機と同一の完了処理を使う。

## 実装予算と検証順序

[移行順序と各段階の完了条件](kernel-structure.md#migration)に従い、旧カーネルの大部分を先に削除する。次に新カーネルを実装し、最後にuserlandのサーバーと呼出元を移行する。途中のOS全体のビルド不能は許容する。以下の検証順序は新カーネルの開発時に用いる。

| 責務 | CとZigを合わせた初期予算 |
|---|---:|
| 起動・CPU・割込・時刻 | 4,000 |
| PCI・ACPI・デバイス・IOMMU | 4,500 |
| Buddy・Slab・物理メモリ・VM・ページテーブル・pager | 5,500 |
| Factory・FD・資源寿命・IPC・待機・futex | 4,000 |
| Task・Thread・スケジューラ | 3,500 |
| syscall・ユーザーコピー・同期・診断 | 2,500 |
| 合計 | 24,000 |

残り5,999行は未配分。テスト、コメント、空行、ACSLを除く。出荷するC、Zig、アセンブリ、生成実装、共有ヘッダーを重複なく数える。言語の移動で予算を増やさない。userlandの純増も併記する。これは予算で、成立の見積もりはまだない。

1. FD置換と失効を小さい決定関数で試す。続いて上の競合例をホストで順序全探索する。待機元を一つ追加して既存の起床元やCPU移動に変更が必要なら境界を再設計する。
2. 新しいCスケジューラで通常切替を検証する。既存のverified_schedとscheduler_connectionはリンクしない。ZigはCPU状態の保存・復元と同期を担当し、Cに退避完了を返す。Frama-Cの証明対象は排他を仮定した状態遷移。実機上の排他と進行は別途検証する。
3. 同一ページをCPUとDMAで共有してunmap、終了、停止失敗を試す。両者の完了前に再割当できないこと、完了後に回収できることを確認する。
4. 初期開発では性能計測を行わず、競合時の状態遷移と資源回収を検査する。ホスト試験だけでSMPやデバイスの動作を合格にしない。

## 履歴資料　旧15入口案

入口ごとに権限の取得元、引数の検証、完了方法をそろえる。操作ごとの引数型と権限は必須。通常の追加は該当する公開ヘッダーとハンドラに閉じる。IPCの直接経路は通常経路と同じ権限検査・状態遷移を使う。この表は旧114操作を機械的に分類した当初案。新ABIの入口、操作名、番号には使わない。

| 入口案 | 現行名から syscall_ を除いたもの |
|---|---|
| `fd` | fd_table fd_close fd_dup fd_get_info fd_set_flags fd_fcntl |
| `io` | fd_read fd_write fd_readv fd_writev fd_ioctl fd_stat |
| `wait` | fd_poll fd_wait_many process_wait thread_wait nanosleep |
| `create` | eventfd_create pipe_create timerfd_create vmo_create pager_port_create ipc_endpoint_create ipc_channel_create |
| `task` | process_create process_kill process_exit thread_create thread_start thread_context thread_kill thread_exit thread_signal process_signal process_signal_ctl process_stop process_continue thread_set_fs_base thread_set_gs_base process_clone process_exec_from process_memory_barrier getpid gettid yield |
| `vm` | process_map process_map_batch process_unmap vm_query mmap munmap mprotect mremap madvise |
| `vmo` | vmo_discard vmo_grow vmo_cache_policy vmo_create_page_view vmo_refresh_page_view vmo_collect_dirty vmo_revoke |
| `pager` | pager_attach pager_wait pager_supply pager_fail |
| `futex` | futex_wait futex_wake futex_wake_wait futex_requeue futex_wake_op futex_pi |
| `ipc_call` | ipc_call |
| `ipc_reply_recv` | ipc_reply_recv |
| `ipc` | ipc_send ipc_recv ipc_reply ipc_reply_extract ipc_recv_wait ipc_notify ipc_notify_wait |
| `device` | capsule_query capsule_platform_enumerate capsule_platform_claim capsule_io_read capsule_io_write capsule_derive_mmio capsule_derive_dma_buffer capsule_derive_dma_mapping capsule_derive_dma_mapping_pages capsule_derive_dma_mapping_from_buffer capsule_dma_set_enabled capsule_derive_irq capsule_irq_route capsule_irq_set_mask capsule_irq_poll capsule_irq_quiesce capsule_irq_retire capsule_pci_enumerate capsule_pci_claim capsule_pci_config_read capsule_pci_config_write capsule_pci_bar_info capsule_dma_pool_create |
| `time` | timerfd_settime timerfd_gettime clock_read clock_gettime clock_getres clock_page_open |
| `system` | log kernel_log_read system_info getrandom system_control |

114操作の実装量は入口をまとめても残る。特にtaskとdeviceは内部で対象と権限ごとに分ける。pollの0件とwaitの期限切れ、終了やsignal returnの特殊な復帰などを混同しない。成功件数とエラーの衝突を解消し、番号の手書き同期をなくすことがABI変更の理由。新カーネルの実装時に全番号を整理して連番にする。その後、libpacha、各サーバー、LPR、直接呼出し、テスト、起動用バイナリを更新する。互換層や版番号は設けない。

## 再現方法と限界

リポジトリ直下で実行する。

```sh
python3 tools/kernel_design/audit.py
python3 tools/kernel_design/interleavings.py
(cd tools/kernel_design && zig test fd_test.zig fd.c -I.)
```

集計には旧ソースの削除後もGit履歴の 2bdbef79 を使う。state/fd.zigの2,234行とsyscall/fd.zigの2,351行のうち、待機周辺は1,260行、VM周辺は773行。state側の表操作・参照関連の抜粋は292行、types.zigのFdEntryからFdTable末尾は93行。固定範囲にある共通処理や補助コードを含む概算で、他ファイルの処理もある。FDの限界費用や削減可能量は算出できない。

試作は表と参照を保持した呼び出し側を仮定する。Cの置換案と世代照合をZigから呼び、権限拡大、同一対象への置換、空き、自己置換、世代上限を検査する。公開、並行処理、参照回収、Frama-Cによる証明は未実施。

独立した順序モデルは登録済みの待機1件を対象に、休眠確定→退避完了、置換→取消の順だけを固定し、IRQと期限を含む6イベントの180通りを確認した。世代照合の省略、二重完了、退避中の実行キュー投入、起床保留の欠落を個別に仮定すると各反例が出る。各イベントは直列化可能と仮定しており、実装がその前提を満たすことや、通知欠落時の進行までは検査しない。

## 旧機能の確認表

左欄は削除した定義から syscall_ を除いた名前。右欄は[新ABI](kernel-structure.md#abi)の対応先。複数名の併記は同じ経路に統合する候補を示す。旧引数や戻り値の互換性は要求しない。対応先の存在だけでは実行結果の同等性を保証できない。

| 旧操作 | 新操作または移管理由 |
|---|---|
| `fd_table` | `fd.table` |
| `fd_get_info` | `fd.inspect` |
| `fd_dup` | `fd.dup` |
| `fd_set_flags` | `fd.flags` |
| `fd_close` | `fd.close` |
| `pipe_create` | `io.pipe` |
| `eventfd_create` | `io.event` |
| `fd_read fd_readv` | `io.read` |
| `fd_write fd_writev` | `io.write` |
| `process_create` | `task.create` |
| `process_clone` | `task.clone` |
| `process_exec_from` | `task.replace` |
| `process_kill process_stop process_continue` | `task.control` |
| `process_exit` | `task.exit` |
| `process_wait` | `task.inspect` と `wait.once` |
| `process_signal` | `task.signal` |
| `process_memory_barrier` | `task.barrier` |
| `thread_create` | `thread.create` |
| `thread_start` | `thread.start` |
| `thread_context` | `thread.context` |
| `thread_set_fs_base thread_set_gs_base` | `thread.tls` |
| `thread_signal` | `thread.signal` |
| `process_signal_ctl` | `thread.signal_state` |
| `thread_kill` | `thread.kill` |
| `thread_exit` | `thread.exit` |
| `thread_wait` | `thread.result` |
| `getpid gettid` | `thread.self` |
| `yield` | `thread.yield` |
| `fd_poll fd_wait_many` | `wait.once` |
| `nanosleep` | `wait.sleep` |
| `ipc_endpoint_create` | `ipc.endpoint` |
| `ipc_channel_create` | `ipc.pair` |
| `ipc_send` | `ipc.send` |
| `ipc_recv ipc_recv_wait` | `ipc.receive` |
| `ipc_call` | `ipc.call` |
| `ipc_reply` | `ipc.reply` |
| `ipc_reply_recv` | `ipc.reply_receive` |
| `ipc_notify` | `ipc.notify` |
| `ipc_notify_wait` | `ipc.take` |
| `futex_wait` | `futex.wait` |
| `futex_wake` | `futex.wake` |
| `futex_wake_wait` | `futex.exchange` |
| `futex_requeue` | `futex.requeue` |
| `futex_wake_op` | `futex.update` |
| `futex_pi` | `futex.pi` |
| `vmo_create` | `memory.create` |
| `vmo_grow` | `memory.resize` |
| `vmo_discard` | `memory.discard` |
| `vmo_cache_policy` | `device.mmio` で属性を固定。通常RAMはWB、異属性の別名を拒否 |
| `vmo_create_page_view` | `memory.map` で元FDの非連続範囲を対象Taskへ一括写像 |
| `vmo_refresh_page_view` | `memory.map` の置換指定で対象Taskの範囲を差し替える |
| `vmo_collect_dirty` | `pager.writeback_begin` と `pager.writeback_end` でファイル書戻し中の再変更を追跡 |
| `vmo_revoke` | `memory.unmap` でMAP権限を持つTaskの指定範囲を撤去。元FDからの一斉失効は行わない |
| `mmap process_map process_map_batch` | `memory.map` |
| `munmap process_unmap` | `memory.unmap` |
| `mprotect` | `memory.protect` |
| `mremap` | `memory.move` |
| `vm_query` | `memory.query` |
| `madvise` | `memory.advise` |
| `pager_port_create` | `pager.create` |
| `pager_attach` | `pager.attach` |
| `pager_wait` | `pager.receive` |
| `pager_supply` | `pager.supply` |
| `pager_fail` | `pager.fail` |
| `capsule_platform_enumerate capsule_pci_enumerate` | `device.list` |
| `capsule_platform_claim capsule_pci_claim` | `device.claim` |
| `capsule_query capsule_pci_bar_info` | `device.inspect` |
| `capsule_io_read capsule_io_write capsule_pci_config_read capsule_pci_config_write` | `device.access` |
| `capsule_derive_mmio` | `device.mmio` |
| `capsule_derive_dma_buffer` | `device.buffer` |
| `capsule_dma_pool_create` | `device.pool` |
| `capsule_derive_dma_mapping capsule_derive_dma_mapping_pages capsule_derive_dma_mapping_from_buffer` | `device.map` |
| `capsule_dma_set_enabled` | `device.enable` |
| `capsule_derive_irq` | `device.irq` |
| `capsule_irq_route capsule_irq_set_mask` | `device.route` |
| `capsule_irq_poll` | `device.ack` |
| `capsule_irq_quiesce capsule_irq_retire` | `device.quiesce` |
| `clock_read clock_gettime clock_getres` | `time.read` |
| `clock_page_open` | `time.page` |
| `timerfd_create` | `time.timer` |
| `timerfd_settime` | `time.arm` |
| `timerfd_gettime` | `time.query` |
| `system_info` | `system.info` |
| `getrandom` | `system.random` |
| `log` | `system.log_write` |
| `kernel_log_read` | `system.log_read` |
| `system_control` | `system.shutdown` |
| `fd_fcntl` | userlandのLPRでコマンドを解釈し、記述子属性と複製はfd.flagsとfd.dupに振り分ける |
| `fd_ioctl` | userlandのサービスが装置固有要求を解釈する。特権操作だけをdevice入口へ渡す |
| `fd_stat` | userlandのfiledがファイル属性を構築し、ネイティブ種別はfd.inspectで取得する |
| `ipc_reply_extract` | `ipc.receive` で返信権をFDとして同時に返すため独立した抽出は廃止 |
