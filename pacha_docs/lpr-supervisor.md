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

[Supervisor](../userland/lpr_supervisor/src/session.c) は起動時に読み取り専用で渡された静的 ELF を Workload にロードし、元の写像を解放する。PID 1 は標準入出力、自己 Task、準備通知を受け取る。Linux 用プロファイルでは FileD 利用端とプロセス登録端も受け取る。管理 FD の配布は [sessiond](../userland/sessiond/src/launch.c) が行う。

PID 1 が終了すると Supervisor は Workload に終了を要求し、購読していた EXITED を受けて終了結果を返す。Supervisor 自身の停止や起動失敗では sessiond が Session 全体を回収する。sessiond が消失した場合は root が Sessions Job を終了する。再試行は新しい Job と Factory を使う。

`python3 -B userland/lpr_supervisor/tests/boot.py` は、二つのセッション、未登録の子、片側だけの終了、予算不足時の再試行とページ返却を QEMU で検査する。

### Linux プロセスの起動と親子関係

[sessiond の起動契約](sessiond.md) の `program` が指定されている場合、PID 1 の静的 ELF は [LPR](../userland/personality/linux/src/entry.c) になる。LPR は FD 7 で FileD に接続し、実行ファイルと動的リンカーをロードした後に準備を通知する。FD 8 はこの Supervisor だけにつながる CALL・WAIT 端点。どちらも Linux の FD 表には公開しない。

1. 親の [LPR](../userland/personality/linux/src/process.c) はファイルごとに子用の端点を用意し、`task.clone` で COW の子 Task を作る。Job と既定 Factory は親と同じになる。
2. 親は自分の専用端へ `LPRS_REGISTER` を送り、未起動の子 Task の WAIT・INSPECT・CONTROL・SIGNAL と、子専用の IPC 受信端を渡す。Supervisor は受信端から呼出元を特定する。
3. Supervisor は子の終了と要求を購読してから PID を返す。親は子を開始して Task FD を閉じる。子は親の呼出端と余分な受信端を閉じ、以降は自分の呼出端を使う。
4. [プロセス表](../userland/lpr_supervisor/src/jobs.c) は子の終了時に Task FD を閉じ、親が wait するまで終了状態を保持する。親が先に終了すると、最も近い生存中の subreaper が子を引き取る。該当する祖先がいなければ PID 1 が引き取る。

### 子の状態変化とシグナル

`wait4` と `waitid` は、子の PID、プロセスグループ、状態の種類を Supervisor に指定する。停止、再開、終了を区別し、終了時の CPU 時間を Task FD を閉じる前に保存する。`WNOWAIT` は結果を残す。SIGCHLD を明示的に無視した親や SA_NOCLDWAIT を設定した親のもとで終了した子は、Supervisor が回収する。

[シグナル処理](../userland/personality/linux/src/signals.c) はハンドラごとに汎用レジスタと復帰時のマスクを Linux 側のスタックに積む。SA_ONSTACK は代替スタックを選び、ネストしたハンドラは実行中のフレームの下に積む。SA_RESTART は中断された読み書きや子の待機で有効になる。転送済みバイトがある場合はそのバイト数を返す。

Supervisor は各プロセスの専用端点へ、子の状態変化、シグナル、端末、FIFO を別ビットで通知する。LPR は古い通知を消費し、条件を調べ、未成立なら端点を待つ。確認後に起きた変化は端点に残る。複数の通知が一つにまとまっても、待機結果は Supervisor と各 FD の現在の状態から求める。

親が `pidfd_open` すると、Supervisor は対象の終了を表す Event を必要になった時点で生成する。Linux 側には待機と複製の権限を渡す。終了は `poll` や `epoll` で検出でき、子を `waitid(P_PIDFD)` で回収した後も読み取り可能の表示が残る。`pidfd_send_signal` は Supervisor のシグナル配送を使う。

`alarm` と `setitimer(ITIMER_REAL)` は同じプロセスのタイマーを設定する。Supervisor は単調時計の期限を Subscription で待ち、満了をまとめて SIGALRM を一回送る。fork した子には設定を引き継がない。CPU 消費時間によるタイマーは未対応。

### 端末とジョブ制御

Supervisor のインスタンスごとに PID 1、SID 1、PGID 1 から始まる。fork は親の SID と PGID を継承する。setpgid の対象は自分または exec 前の直接の子に限り、別の SID のグループには参加できない。setsid に成功すると呼出元の PID が新しい SID と PGID になる。

[termd](termd.md) に登録する通知端は PTY ごとに異なる。Supervisor は各 PTY に制御セッションの SID と前景の PGID を記録する。たとえば一つの SSH サーバーに二人がログインすると、それぞれのシェルが別の PTY を制御する。片方で Ctrl+C を入力すると、その PTY の前景グループに SIGINT が届く。シェルのジョブ番号とプロセスグループの対応はシェルが保持する。

既定動作の停止と再開には Task の STOP と RESUME を使う。親は wait4 の WUNTRACED、WCONTINUED で状態を取得できる。SIGINT などによる終了はシグナル番号を wait 状態に残す。バックグラウンドからの端末読み取りは SIGTTIN、前景の変更、端末属性の設定、TOSTOP が有効な場合の書き込みは SIGTTOU の対象になる。Linux のプロセスグループを切り替えても、カーネルの Job と Factory は変わらない。

### FD の共有と待機

[ファイル操作](../userland/personality/linux/src/files.c) には native libc の FileD クライアントを使う。fork 前に Direct Queue を切断し、親子が次の I/O で個別に接続する。複製したファイルの読み取り位置は共有する。Linux の FD 番号と CLOEXEC は各 LPR が保持する。

[ストリーム](../userland/personality/linux/src/streams.c) の dup は同じ記述を参照する。fork 後も O_NONBLOCK と signalfd のマスクは共有写像にあり、パイプのバッファ、eventfd のカウンタ、timerfd の期限は各カーネルオブジェクトが保持する。eventfd は EFD_SEMAPHORE 指定時に SEMAPHORE、それ以外で DRAIN を選ぶ。signalfd は読み手の Supervisor 端点からマスクに一致する保留シグナルを取り出す。

[名前付き FIFO](../userland/lpr_supervisor/src/fifo.c) の名前表は Supervisor ごとに独立する。読み手と書き手の待ち合わせ、fork、終了時の端点管理を Supervisor が担当し、データは委譲された Pipe を直接流れる。unlink すると名前が消え、最後の利用者が閉じるまで既存の接続が残る。現在の名前は先頭の / を除いて 51 バイトまで。FileD の永続 inode やディレクトリ列挙との連携は未実装。

[poll・select](../userland/personality/linux/src/poll.c) は待機中の対象と専用端点を Subscription に登録する。[epoll](../userland/personality/linux/src/epoll.c) は待機の間も購読を保持し、番号と記述の組で登録を識別する。Pipe、Event、Timer は Subscription の cookie から登録を直接引き、EDGE と ONESHOT もカーネルで判定する。別名を同じ epoll に重複登録するときだけ、WAIT 権限に絞った監視用 FD を複製する。端末、signalfd、名前付き FIFO は Supervisor の状態も関係するため、通知後に再照会する。

子は fork 時点の登録を継承し、最初の待機時に自分の端点で購読し直す。fork 後の epoll_ctl の変更や ONESHOT の消費は親子間で共有されない。

`vfork` は子の exec 成功または終了まで親を止める。子のアドレス空間は fork と同じ COW で、親の私有領域への書き戻しは行わない。

[execve と execveat](../userland/personality/linux/src/image.c) は次の ELF、動的リンカー、スタックを準備し、成功時に旧イメージと追加写像を外して CLOEXEC を適用する。単一スレッドで位置独立の ELF に移る場合は、[資格情報の計算](#exec-credentials)に応じて同じ Task を使える。固定配置の ELF は旧イメージと同じ番地を使えるように新しい Task にロードする。

[FD 表](../userland/personality/linux/src/files.c) は新規 open ごとに比較用の番号を割り当てる。dup、fork、SCM_RIGHTS は同じ番号を引き継ぐため、同一プロセス内の `kcmp(KCMP_FILE)` で独立した open と区別できる。番号だけではファイルを操作できない。`close_range` は閉鎖と CLOEXEC の一括指定に対応する。

### ファイルの変更通知

[inotify](../userland/personality/linux/src/inotify.c) は監視 FD ごとに監視対象と読み出し待ちのイベントを共有メモリに置く。親子が同じ監視 FD を保持していれば、子の作成・書込み・名前変更・削除を親が読める。ディレクトリへの通知には直下の名前を付け、移動元と移動先を同じ cookie で結ぶ。空のキューに最初の通知が入ったとき Event を立て、最後の一件を読んだときに消費する。

監視対象は一つの FD につき 32 件、キューは 64 KiB。照合にはパスを使う。別名のハードリンク経由の操作、監視 FD を持たないプロセスや FileD の別クライアントによる更新、共有写像への書込みは追跡できない。

### UNIX ドメインソケット

[Supervisor のソケット表](../userland/lpr_supervisor/src/unix.c) は Linux セッションごとに独立する。二つのセッションが同じ抽象名やパス名を同時に使える。呼出元はプロセス専用の端点から決め、ソケット番号を使う操作ではそのプロセスの参照を確認する。

| 操作 | 管理する状態 |
|---|---|
| socket、socketpair | STREAM、DGRAM、SEQPACKET。socketpair は接続済みの両端を同時に返す |
| bind、unlink | 抽象名は長さを含むバイト列で比較し、最後の参照が消えると解放する。パス名は unlink まで残り、削除後も成立済みの接続は使える |
| listen、connect、accept4 | 接続成立時に受理待ちの端を作る。受理前に送られた本文もその端が保持する |
| read、write、sendmsg、recvmsg | ストリームでは未読部分を残す。データグラムと順序付きパケットでは一回で一通を消費し、収まらない部分を MSG_TRUNC で知らせる |
| shutdown、close | 送信側を閉じた後も相手は受信済みの本文を読み切れる。接続相手の番号だけでは寿命を延ばさない |
| SO_PEERCRED、SO_PASSCRED | 接続時の実効 ID と、送信時の実 ID を区別する。PID は同じ Supervisor 内の値を使う |

[LPR](../userland/personality/linux/src/unix.c) はプロセスごとに共有窓を一つ持ち、fork 後の子は最初の利用時に自分の窓を取得する。受信キューの上限は端点あたり 64 KiB と 256 件。待機中は LPR のロックを解放する。Supervisor が状態変化を専用端点に通知し、poll と epoll はその通知を購読して対象の状態を再照会する。

#### SCM_RIGHTS と寿命

[制御メッセージの変換](../userland/personality/linux/src/rights.c) は、送信時に Linux FD を参照して必要な権限を取り出し、受信時に受信者の表へ新しい番号を割り当てる。1 通につき最大 253 個を複数の IPC に分けて預け、本文の投入時にまとめて公開する。途中で失敗した場合は預けた分を解放する。

- [FileD の複製](../userland/filed/src/client.c) は操作端と共有窓を受信者用に確保し、ファイル位置を共有する。受信側はこの端点を使い、転送元のハンドル番号を自分のディレクトリ操作には使わない。
- pipe、eventfd、timerfd、memfd はカーネル FD と記述の状態ページを渡す。signalfd、UNIX ソケット、null・zero・full・random・urandom も転送できる。受信側の FD_CLOEXEC は MSG_CMSG_CLOEXEC で指定する。
- 動的に開いた PTY の master と slave は記述の状態ページと寿命用の端点を渡す。転送中に送信者が閉じても、受信キューの参照が残る。
- MSG_PEEK はキューに参照を残す。通常受信で制御領域に収まらない分は解放し、MSG_CTRUNC を返す。制御情報を取らない read でも未使用の FD は解放する。
- プロセスの参照と転送中の参照を起点に、受理待ちの端とキュー内のソケットをたどる。キュー同士の循環だけで残ったソケットは未読 FD ごと回収する。

パス名の登録先はセッション内の名前表で、FileD のディレクトリ一覧やほかのセッションには現れない。転送したディレクトリを基準にした相対パス操作、FIFO・epoll・procfs の FD 転送は未対応。

<a id="scm-receive"></a>
#### SCM_RIGHTS の受信者と検査の時点

一つのソケットを親子で共有しているとき、どちらが `recvmsg` するかは送信時には決まらない。送信と受信の間に受信者が `setuid` や `execve` を呼ぶこともある。[Supervisor のキュー](../userland/lpr_supervisor/src/unix.c)には転送する記述への参照を置き、取り出したスレッドの資格情報で FD ごとに受信を判定する。

1. `sendmsg` で送信者が指定した各 FD の参照を確保し、ソケットへの送信を検査する。送信者が FD を閉じても、キューは同じ記述を保持する。
2. `recvmsg` で Supervisor は受信要求の端点から呼出元を確定する。ソケットを作ったプロセス、接続時の相手の資格情報、`SCM_CREDENTIALS` の値は受信者の決定に使わない。
3. 通常ファイルは [FileD が受信者の資格情報で検査する](filed.md#linux-receive)。FileD を経由しないソケットや pipe、memfd については、Supervisor が開いた主体と対象のラベル、アクセスモードを記述とともに保持し、同じポリシーに照会する。許可された記述だけを受信側の FD 表に入れる。
4. 受信側は送信側とファイル位置や `O_NONBLOCK` を共有する。`FD_CLOEXEC` は新しい番号ごとの属性で、`MSG_CMSG_CLOEXEC` を指定したときだけ立てる。

たとえば A、B、C の順で送り、B の受信を拒否された場合、本文と A を返し、`msg_flags` に `MSG_CTRUNC` を立てる。通常の受信では B と C の転送用参照を解放する。`MSG_PEEK` はキューに三つとも残し、次に読むスレッドについて再び先頭から検査する。これは [Linux の制御メッセージの取出し](../kobox2/linux-sandbox/net/core/scm.c)と同じ扱いである。

### 新 ABI と既存コードの対応

| 機能 | 新 ABI で使うコードと理由 |
|---|---|
| 命令判定 | [既存の Zydis スキャナ](../userland/personality/linux/decoder/patch_scan.c) を共用する。カーネルは[0 番地の固定写像](kernel/memory.md)を許可する。LPR は [zpoline の入口](../userland/personality/linux/src/zpoline.c) をこのページに置く |
| システムコール | [旧 dispatch](../userland/personality/linux/runtime/lpr_dispatch.c) は旧 IPC、専用 Thread ページ、サービスごとのプロトコルに依存する。新しい [dispatch](../userland/personality/linux/src/entry.c) では時計、乱数、VM の共通操作を native libc に渡し、割り込み可能な futex 待機は LPR で処理する |
| ファイル | [Linux の FD 表](../userland/personality/linux/src/files.c) が番号を変換し、[native libc のキュー](../musl/pachaos/syscall/file_queue.c) に接続する。旧サービス群をリンクせずに FileD を使用できる |
| メモリ | [Linux 側の写像一覧](../userland/personality/linux/src/memory.c) は部分解除と exec の後始末に使う。カーネルには通常の匿名写像、ファイル写像、保護変更として渡す |

動的リンカが共有ライブラリを実行可能にマップするとき、実行セグメント内の定数にも `syscall` と同じバイト列が現れる。命令の境界を一意に判定できない場合だけ、LPR はマップ元の FD から [FileD と共通の処理](../userland/filed/src/code_ranges.c)で `.eh_frame` の関数範囲を読む。候補が関数範囲の外にあると判定できればデータとして残し、判定できなければマッピングを拒否する。

### 実装範囲

[Linux 統合試験](build.md#linux-セッションの起動試験) は x86_64 musl の動的リンク、BusyBox の対話入力、子プロセス、TLS、標準シグナル、futex、ファイル写像を対象とする。入力にはパイプまたは [Linux PTY](termd.md) を選べる。[対話試験](../userland/personality/linux/tests/integration/terminal_test.py) は二つの Supervisor で同じ PID と PGID を使い、片側だけを停止、再開、終了する。

[ログイン試験](build.md#linux-login)は glibc、NSS、Linux-PAM を使う。`login` が開いたセッション内で `su` と `sudo` を実行し、[UID と SELinux ドメインの変化](sessiond.md#su-sudo)、親シェルの資格情報、端末と終了値を確認する。

### スレッドと待機

[clone と clone3](../userland/personality/linux/src/threads.c) のスレッド生成では、Supervisor がセッション内の PID と共通の番号空間から TID を発行する。各 Thread は native pthread として起動し、ゲストの FS、GS から参照する呼出用スタック、例外スタック、復帰先、シグナルマスク、代替スタックを個別に持つ。Linux の FD 表と写像一覧は同一 Task の全 Thread が共有する。

[zpoline の入口](../userland/personality/linux/src/gate.S) は GS をスレッド固有の保存領域に予約する。FSGSBASE 対応時は、入口で GS 基底が 0 または保存領域の自己参照と不一致ならレジスタを書き込む前に例外スタックへ移り、終了値 126 で停止する。ゲスト独自の GS 利用は未対応。自己参照の検査は誤用の検出用で、同じアドレス空間からの偽装は防げない。

[TLS の切替](../userland/personality/linux/src/zpoline.c) は対応 CPU で入口ごとに実際の FS を読み取る。ゲストが直接 WRFSBASE を使ってもその値が ARCH_GET_FS と復帰に反映される。通常の処理では native FS と guest FS を WRFSBASE で切り替え、非対応 CPU では従来の `thread.tls` を使う。対応の判定は [カーネルの CPU 初期化](kernel/thread.md) と組み合わせて使う。

LPR は各 Thread の開始時に `thread.signal_defer` で IPC と wait を指定してから配送先を登録する。Supervisor が状態変更を確定した後でも返信だけが信号で失われるのを防ぐ。通常の syscall の前後ではネイティブのシグナルマスクを変更しない。ゲスト実行中の信号は直接処理し、LPR の呼出用スタック上では同じ番号の最初の送信者を記録し、ゲスト復帰時に配送する。Linux のシグナルマスクと割り込み判定は引き続き Supervisor と連携する。

通知端点を監視できない [futex](../userland/personality/linux/src/threads.c) は直接割り込める。待機の直前に保留ビットを検査し、検査から SYSCALL 命令までに配送されたら検査からやり直す。カーネルから戻った後の配送では完了結果を保持する。UID・GID の実値と実効値の取得は Thread が参照を持つ読み取り専用の資格情報を使い、プロセス全体のロックを取得しない。

LPR は共有状態を操作するシステムコールでロックを取る。futex、Subscription、通知の待機中にはロックを解放する。待機中のパイプや epoll は最後の FD が閉じても進行中の操作が参照を保持する。終了時には robust list を処理し、`clear_child_tid` をクリアして待機者を起こす。

[スレッド](../userland/personality/linux/src/threads.c)は musl pthread の共有設定で生成する。fork 後の子には呼出スレッドだけが残る。資格情報とシグナルマスクは呼出元から引き継ぐ。FD 表は通常共有し、`unshare(CLONE_FILES)` と `close_range(CLOSE_RANGE_UNSHARE)` は呼出元の表を分離する。別の表にある FD への close は各表が参照するファイル記述の寿命に従う。

任意の TID を指定するシグナル配送、PI futex、部分ビットマスクによる futex 起床には未対応。

### 共有メモリと COW

匿名の `MAP_SHARED` は親子で同じ Memory を参照する。[memfd](../userland/personality/linux/src/memfd.c) は Memory の FD と、長さ・オフセット・シールを持つ共有ページで構成する。dup と fork はオフセットを共有し、pread と pwrite は位置を変更しない。FD を閉じても写像が残る間はデータが残る。私有写像の書き込みは COW で分離する。

シールは SEAL、SHRINK、GROW、FUTURE_WRITE に対応する。既存の共有書込み写像を全 Task にわたって調べる WRITE と、memfd の実行可能写像は未対応。

[System V 共有メモリ](../userland/lpr_supervisor/src/sysv_shm.c) のキーと ID は Supervisor ごとに管理する。共有領域と UNIX ソケットの転送窓、pidfd の終了イベント、プロセスのタイマーは Workload Factory で確保する。shmat ごとに一つの参照を持ち、fork で子の分を追加し、shmdt、最後の区間の解除、exec、終了で回収する。IPC_RMID はキーを直ちに解放する。既存の写像は最後の参照がなくなるまで利用できる。部分解除の跡に置かれた別の写像は shmdt の対象に含めない。

`mremap` は匿名私有写像全体の縮小・拡張と空き領域への移動に対応する。`mincore` は各ページの常駐状態を照会する。`MADV_DONTNEED` と `MADV_FREE` は匿名私有ページを即時に破棄する。

[mlock](../userland/personality/linux/src/locked.c) は常駐済みの匿名私有ページを対象とする。重複範囲を一度だけ数え、明示的な破棄を拒否する。未常駐ページを含む場合は EAGAIN。ロックは fork した子や exec 後のイメージに引き継がない。mlockall とロック中の拡張・移動は未対応。

### 資源制限とシステム情報

[資源制限](../userland/personality/linux/src/resources.c) はプロセス単位で保持する。RLIMIT_NOFILE は Linux FD の新規割り当て、RLIMIT_MEMLOCK はロックするページの合計に適用する。ほかの上限は値の保持のみ。Factory の予算は別に適用される。getrusage は実行時間を返し、子については回収した時点で累積する。

スケジューラの照会では SCHED_OTHER と優先度 0 を返す。リアルタイム方針への変更、名前空間作成、時刻変更、mount、reboot は許可しない。membarrier の QUERY は 0。[seccomp フィルターと隔離の制約](../userland/personality/linux/SECCOMP.md)を参照。

### /proc・/dev・/sys

[パス解決](../userland/personality/linux/src/virtual.c) は Linux Task 内で行う。仮想ディレクトリに対する openat、stat、readlink、getdents64、chdir は同じ名前空間を参照する。/proc は LPR と Supervisor だけで解決する。/sys と /dev は組み込み項目を優先し、そのほかの名前をセッションの FileD 接続で引く。両方が持つディレクトリを開くと、同名の項目を一つにまとめる。FileD の一覧取得には GETDENTS が必要。

| パス | 情報源と見える範囲 |
|---|---|
| `/proc/<pid>` | [Supervisor のプロセス表](../userland/lpr_supervisor/src/jobs.c) にある同一セッションの PID。stat、status、comm、cmdline、exe、task、mounts を公開する。ゾンビは回収まで残る |
| `/proc/self`、`/proc/thread-self` | 呼出元の PID と TID。task ディレクトリには実際に割り当てた TID が並び、終了すると消える |
| `/proc/self/fd`、`maps`、`cwd` | 自分の Linux FD、ゲストの ELF・スタック・mmap 領域、作業ディレクトリ。LPR 内部の管理 FD や例外スタックは含まない |
| `/dev` | null、zero、full、random、urandom、fd、stdin、stdout、stderr、tty。乱数は native の乱数源、tty はセッションの [termd](termd.md) を使う |
| `/sys/devices/system/cpu` | カーネルの CPU 数から online、present、possible、cpuN/online を読み取り専用で公開する |

[procfs](../userland/personality/linux/src/procfs.c) はテキストとディレクトリ一覧を開いた時点で作成する。読み取り位置は dup・fork で共有する。実行パスと argv は合わせて最大 8192 バイト。Supervisor は全断片を受信してから公開し、読み取り中に exec が入った場合は異なるイメージの断片をつなげず EAGAIN を返す。別の実 UID のプロセスの cmdline と exe は、呼出元のファイルシステム UID が 0 の場合に参照できる。

[システム統計](../userland/personality/linux/src/statistics.c) はマシン全体の値を使う。CPU ごとに `system.usage` を読み、user、kernel、idle、IRQ の累積時間を /proc/stat では 100 Hz、/proc/uptime の第 2 欄では全 CPU の idle 秒数に変換する。CPU 間の取得時刻には差がある。cpuinfo は呼び出した CPU の CPUID からモデルと主な機能を取得する。meminfo の MemFree と MemAvailable はどちらも通常割当可能なページ数を使う。各サーバーのキャッシュや回収可能量は集計していない。

/sys/bus/pci/devices には [FileD](filed.md) が公開したストレージの PCI 関数が並ぶ。公開範囲は接続先のファイルシステムと資格情報で決まる。同じ公開ツリーを共有するセッションには同じ属性が見える。CPU ホットプラグや sysfs 経由の設定変更には未対応。プロセス状態は停止中とゾンビ以外を R で表示する。

### 資格情報と FileD

[Supervisor](../userland/lpr_supervisor/src/credentials.c) は各スレッドの UID・GID、補助グループと [Linux capability](#linux-credentials) を管理する。スレッドの作成時には親の記録を共有し、変更に成功したスレッドだけが新しい記録を使う。`umask` は同じ Task 内で共有する。

[LPR](../userland/personality/linux/src/credentials.c) は読取り専用の Memory から資格情報を参照する。変更を要求すると、Supervisor が変更前の権限を調べ、[FileD の利用端](filed.md#linux-credentials)と新しい記録をまとめて返す。FileD を使わない環境には記録だけが届く。補助グループは最大 65,536 件で、件数に応じて領域を確保する。

パスの検索には呼出スレッドの利用端を使う。開いている FD は次に使うときに[同じファイル記述を現在の登録へ移す](filed.md#linux-credentials)。接続が変わるときは旧 Direct Queue を外す。

[ファイル属性とパス操作](../userland/personality/linux/src/metadata.c) は FileD の既存のストレージ操作に接続する。renameat と linkat はそれぞれの dirfd を基準にし、symlinkat のリンク先は入力どおりに保存する。属性変更には FileD の SETATTR が必要。[拡張属性](../userland/personality/linux/src/xattr.c)の取得・列挙・設定・削除には [FileD と kobox2](filed.md#linux-exec) を使う。

通常の exec は保存 ID とファイルシステム用 ID を実効 ID にそろえ、[capability を再計算する](../userland/lpr_supervisor/src/capabilities.c)。最初の PID 1 はプロファイルの資格情報で起動する。以降の exec では [ELF の属性](#exec-credentials)を適用する。

以下は Linux 実行環境全体の設計を示す。

**一つの Linux 実行環境に一つの Session Factory と一つの lpr_supervisor を割り当てる。** 一つの Supervisor の下で複数の利用者が[ログイン](sessiond.md#linux-login)できる。デスクトップと SSH を別々に起動した場合は、それぞれに PID 1 があり、片方の停止はもう片方のプロセスや予算に影響しない。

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
| sessiond | セッション識別子、Factory と Job の管理 FD、Supervisor の Task FD | 予算とサービス権限を配り、終了と最終回収を確認する |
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

[FileD](filed.md) の管理端は root が保持する。Supervisor は起動側から受け取った IDENTITY 付きの端点で、その操作権の範囲内の受付端を発行する。Linux Task に渡る受付端には IDENTITY がない。

同じ UID や同じパスのファイルを意図して共有する場合もある。別々の端点だけではファイルツリー、ネットワーク、デバイス内部の状態は分離されない。名前空間やアクセス範囲は提供側の機能と配布ポリシーで決める。セッション間で明示的に転送した FD の寿命も追跡対象になる。

## 4. セッションの状態と起動

```mermaid
stateDiagram-v2
    [*] --> Allocating
    Allocating --> Starting: 二つの子を確保
    Starting --> Running: Supervisor と PID 1 が起動
    Allocating --> Draining: 確保失敗
    Starting --> Draining: 起動失敗
    Running --> Stopping: 停止要求または PID 1 終了
    Running --> Draining: Supervisor 消失
    Stopping --> Draining: 終了合意または期限到達
    Draining --> Retained: 残存参照あり
    Retained --> Draining: 参照の返却を確認
    Draining --> Closed: 予算返却を確認
    Closed --> [*]
```

1. sessiond は管理端で起動対象、サービスの許可リスト、K/U 上限を受け取る。生成ごとにセッション識別子を発行する。UID は識別子の代わりに使わない。
2. Session Factory から二つの子 Factory を作る。sessiond は自分の所属 Job の下に Session Job、その下に Workload Job を作り、終了監視を用意する。
3. Supervisor Factory に課金して Session Job 直下に Supervisor を起動する。初期 FD には自己 Task、sessiond との専用端点、Workload Factory と Workload Job の USE、許可したサービスの窓口を入れる。
4. Supervisor は PID 表と永続購読を用意し、管理要求を受けられることを通知する。sessiond は初期プログラム、引数、環境、資格情報と標準入出力を渡す。
5. Supervisor は Workload Factory と Workload Job を明示して PID 1 の Task を作り、実行イメージと初期 Thread を準備する。Supervisor が終了を購読してから Thread を開始する。
6. PID 1 の起動確定をもって Running を通知する。起動途中の切断や期限切れは、公開済みの FD と起動済み Task を記録に従って回収する。

同じセッション識別子のまま Supervisor だけを再起動しない。プロセス表を失った場合は元のセッションを回収し、新しい識別子で作り直す。

## 5. Supervisor 内の状態

一つの Supervisor が一つのプロセス表を更新する。通常の要求、Task の終了、期限、sessiond の停止要求を一つの Subscription で受け取る。ファイル読み込みや他サービスからの応答待ちでこのループを止めない。長い処理は完了通知と操作記録を使って再開する。

| 記録 | 内容 | 解放条件 |
|---|---|---|
| セッション | sessiond との端点、Workload FD、起動ポリシー、受付状態 | 全登録と未完了要求の整理後 |
| プロセス | PID、再利用を識別する世代、親、PGID、SID、Task FD、サービス登録 | 終了結果の消費または自動回収後 |
| スレッド | TID、所属プロセス、資格情報への参照、スレッド宛て配送に必要な参照 | スレッド終了時 |
| 待機 | 呼出元、対象条件、返信権、取消状態 | 返信、取消、呼出元終了のいずれか一度 |
| 生成途中の子 | 予約 PID、親、操作識別子、取得済み FD、開始状態 | プロセス表への移行または取消時 |

Linux の `setsid()` はこの表の SID とプロセスグループを変更する。Session Factory と Supervisor の選択は変わらない。ここでの SID は端末のジョブ制御に使うセッション ID である。SELinux の security ID とは別に管理する。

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

<a id="linux-credentials"></a>
### スレッドの資格情報

たとえば、実 UID が 1000、実効 UID と保存 UID が 0 のプログラムは、`seteuid(1000)` の後でも保存 UID を使って `seteuid(0)` で戻れる。三つの UID を全て 1000 に変えた場合、0 に戻るには `CAP_SETUID` が要る。LPR は変更したい値を渡し、Supervisor が変更前の ID と権限から可否を決める。

| 保持するもの | 使う操作 |
|---|---|
| 実・実効・保存 UID と GID | `getresuid`、`setresuid`、一時的な権限変更、シグナルの宛先検査 |
| ファイルシステム用 UID と GID、補助グループ | [FileD の利用端](filed.md#linux-credentials)で行うパス検索、作成、属性変更 |
| Linux capability の五つの集合、`securebits`、`no_new_privs` | 特権操作、ID 変更に伴う権限の増減、実行ファイルからの権限取得 |
| SELinuxの現在と直前のコンテキスト、次の exec とオブジェクト作成時の指定 | ドメイン遷移、ファイルの作成、プロセス間の操作 |

[Supervisor](../userland/lpr_supervisor/src/jobs.c) はスレッドごとに専用の要求端点を登録し、購読時の cookie から PID と TID を引く。どちらの番号もその Supervisor の寿命内で再利用しない。子の状態変化などの通知にはプロセス共通の端点を使う。同一 Task のスレッドはアドレス空間とネイティブ FD 表を共有する。スレッドごとの値は Linux のシステムコールが参照する状態であり、相互に隔離する単位は Task である。

同じ値を持つスレッドは一つの記録を参照できる。変更時は旧記録で許可を判定し、新しい記録と FileD の登録を用意する。準備中の失敗や返信先の消失では新しい参照を返し、元の記録を維持する。成功した変更だけを次の要求から参照する。`umask` は作業ディレクトリと同じく `CLONE_FS` で共有する。

#### ID と補助グループ

- `CAP_SETUID` を使える呼出元の `setuid` は実・実効・保存 UID をまとめて変える。権限がなければ実 UID または保存 UID を実効 UID に選べる。`setresuid` は指定のある欄だけを変え、権限がなければ変更前の三つの ID から選ぶ。GID にも `CAP_SETGID` で同じ規則を適用する。
- 実効 ID を変えるとファイルシステム用 ID も更新する。`setfsuid` と `setfsgid` はファイルシステム用の値だけを対象とし、許可されなかった場合も変更前の値を返す。
- `setgroups` には `CAP_SETGID` が要る。上限は [NGROUPS_MAX](../kobox2/linux-sandbox/include/uapi/linux/limits.h) の 65,536 件。0 件で全て外す。件数と領域長を照合し、共有メモリから全件を取り込んでから置き換える。途中の失敗でグループの一部だけを残さない。`getgroups(0, NULL)` は必要件数を返し、正の指定件数が足りなければ `EINVAL` を返す。

Linux のシステムコールで値を変える対象は呼出スレッドである。POSIX の `setuid()` をプロセス全体に適用する libc は、各スレッドで同じ変更を実行する。

#### Linux capability

| 集合 | `/proc/<pid>/status` | 意味 |
|---|---|---|
| Permitted（P） | `CapPrm` | 自分の Effective に移せるビット |
| Effective（E） | `CapEff` | 現在の操作の権限検査に使うビット |
| Inheritable（I） | `CapInh` | exec 時に実行ファイルの Inheritable と組み合わせるビット |
| Bounding（B） | `CapBnd` | ファイルの Permitted から取得でき、また Inheritable に新たに追加できる範囲 |
| Ambient（A） | `CapAmb` | 通常のプログラムを exec した後にも有効にするビット |

PID 1 の初期値は起動元が許可したプロファイルから取る。初期の I と A は空とし、P と E は B の範囲内で与える。たとえば利用者 ID の切替を行うログインプログラムには `CAP_SETUID` と `CAP_SETGID` が要る。FileD の発行端やデバイスの FD をこれらのビットに変換する処理はない。

`capget` は指定したスレッドの P、E、I を返す。`capset` で変更できるのは自分の三集合で、変更後も E ⊆ P を満たす必要がある。P は追加できない。I に追加するビットは B に含まれ、`CAP_SETPCAP` がなければ変更前の P にも含まれていなければならない。P または I から外れたビットは A からも外す。許可されない変更は `EPERM` で全体を拒否する。

SELinux が有効なときは `process:getcap`、`process:setcap` を照会と変更のそれぞれで検査する。ビットを使う時点でも、呼出元のドメインに対応する `capability` または `capability2` クラスの許可を要する。

| `prctl` | 変更の効果 |
|---|---|
| `PR_CAPBSET_READ`、`PR_CAPBSET_DROP` | B のビットを調べる。削除には `CAP_SETPCAP` が要る。削除しても既存の P、E、I は維持し、子孫も B へ戻せない |
| `PR_CAP_AMBIENT` | 照会、追加、削除、全消去。追加には P と I の両方が必要で、`NO_CAP_AMBIENT_RAISE` が立っていれば拒否する |
| `PR_SET_SECUREBITS`、`PR_SET_KEEPCAPS` | UID 0 の扱いと UID 変更時の補正を指定する。ロックした設定は子孫でも変更できない |
| `PR_SET_NO_NEW_PRIVS` | 一度立てると解除できない。fork と exec を越えて維持し、`NoNewPrivs` に表示する |

通常は実効 UID が 0 から非 0 に変わると E を空にし、0 に戻ると P を E にコピーする。実・実効・保存 UID の最後の 0 が外れると P、E、A を空にする。`KEEP_CAPS` はこのとき P を残す。`NO_SETUID_FIXUP` は UID 変更に伴う補正を止める。ファイルシステム用 UID だけを変える場合の補正は、[Linux の commoncap](../kobox2/linux-sandbox/security/commoncap.c) が定めるファイル操作用のビットに限る。

たとえば E から `CAP_SETUID` を外しても P に残っていれば、自分の `capset` で E に戻せる。P からも外すと同じ操作では戻せない。さらに B から外せば、そのビットをファイルの Permitted から取り直す経路も閉じる。

<a id="selinux-context"></a>
#### SELinux コンテキストの照会と変更

[LPR の procfs](../userland/personality/linux/src/procfs.c) は `/proc/thread-self/attr/` と `/proc/<pid>/task/<tid>/attr/` を対象スレッドに結び付ける。`/proc/self/attr/` から自分の属性を操作する場合も呼出スレッドを使う。別プロセスへの照会には Supervisor の可視範囲と SELinux の `process:getattr` を適用する。

| 属性 | 読み書きの意味 |
|---|---|
| `current`、`prev` | 現在と直前のコンテキスト。`prev` は読取専用。`current` の変更には `setcurrent`、`dyntransition` とスレッド間の共有状態の検査が要る |
| `exec` | [setexeccon](https://man7.org/linux/man-pages/man3/setexeccon.3.html) が指定する次の実行先。設定には `process:setexec` を検査する。解除するとポリシーの既定の遷移に戻る |
| `fscreate`、`keycreate`、`sockcreate` | ファイル、鍵、ソケットを新規作成するときの指定。各属性の設定権を検査する。既存の対象のラベルは変わらない |

たとえば、あるスレッドで `exec` を指定してから fork すると、子と親の両方に指定が残る。子が実行に成功すると、子だけが `prev` に旧主体、`current` に新主体を持ち、`exec` と三つの作成用属性は空になる。実行が拒否された場合はどの属性も変わらない。

[属性の変更](../userland/lpr_supervisor/src/policy.c)では、Supervisor が要求端点から現在の主体を選び、書き込まれた値を `context` で照合する。属性は終端を含めて 256 バイト以内で、空の指定は解除に使う。`current` は空にできず、複数スレッドが生きている間の別ドメインへの変更は `EPERM` になる。`keycreate` の指定には鍵の型に対する `key:create` も要る。LPR で扱う鍵の属性は指定の保持と検査までである。

#### selinuxfs の照会

`/sys/fs/selinux` は FileD が公開した [kobox2 の selinuxfs](kobox2-design.md#selinuxfs) を参照する。LPR はマウントが見えるときに `/proc/self/mounts` に記載し、`statfs` には実際のファイルシステムの情報を返す。照会には Linux のファイル記述を使う。たとえば `context` にコンテキストを書き、同じ FD から検証結果を読み取る。

Supervisor は起動時に [FileD の照会専用端](filed.md#policy-query)を開き、PID 1 の初期コンテキストを検証する。プロセス、ソケット、[制御端末](termd.md#login-label)、[Capsule の管理要求](sessiond.md#capsule-control)を判定する際は、要求を受けた端点に対応するスレッドの資格情報を使う。Capsule 内で `/sys` が見えない場合や、同梱したプログラムを `--filed=none` で実行する場合も同じ照会端を使う。

[Capsule の管理要求](sessiond.md#capsule-control)では、Supervisor が送信端を保持し、呼出スレッドの現在のドメインで `fd:use` を検査する。許可された要求に読み取り専用の資格情報を添える。sessiond はその実効 UID で管理対象を選ぶ。同じ Supervisor に複数の利用者が接続しても、一人の認証や UID 変更は他の利用者の判定に影響しない。

[判定処理](../userland/lpr_supervisor/src/policy.c)は `class` から権限番号を、`access` から許可ビットを得る。照会中に `status` の更新番号が変われば `EAGAIN` を返す。直近の許可は Supervisor ごとに保管し、毎回 `status` を読んでポリシーの世代と強制モードを確認する。主体、対象、クラス、権限のいずれかが変わった場合は別の判定になる。照会に失敗したときは過去の許可を使わない。

この構成で使う Linux 6.18.48 の [`user` ハンドラ](../kobox2/linux-sandbox/security/selinux/selinuxfs.c)はユーザーごとのコンテキスト列挙をサポートせず、件数 0 を返す。

#### UNIX ソケットとシグナル

ソケットは作成時のラベルを保持する。接続時には発信側から待受側への `unix_stream_socket:connectto`、データグラムの送信時には宛先への `unix_dgram_socket:sendto` を検査する。`SO_PEERSEC` はストリームと順序付きパケットの接続時に保存した相手のコンテキストを返す。バッファが短い場合は必要な長さを返して `ERANGE` とする。ソケット自体への許可があっても、同時に送った [SCM_RIGHTS](#scm-receive) の各 FD には受信時の検査がある。

シグナルは送信時のスレッドと対象プロセスから判定する。権限の照合と配送は[待機と同じプロセス表](#signal-permission)を使う。

### fork と clone

子は呼出スレッドの ID、補助グループ、五つの集合、`securebits`、`no_new_privs` を引き継ぐ。fork 後に子が権限を落としても親の集合は変わらない。

**SELinux の属性**　次の exec の指定も親子それぞれに残る。子が先に exec しても親の指定は消費しない。

1. [呼出元の LPR](../userland/personality/linux/src/process.c) が FD 表を固定し、子専用の FileD 端点と Supervisor への接続を準備する。`task.clone` で同じ Workload 内に子 Task を作る。
2. 親は子の初期 Thread を停止状態で作り、子 Task の監視・終了に必要な権限と専用の受信端を Supervisor に渡す。`CLONE_PIDFD` の場合は子の開始前に親の FD 番号も確保する。空きがなければ未登録の子 Task を破棄して `EMFILE` を返す。
3. [Supervisor](../userland/lpr_supervisor/src/jobs.c) は呼出元の資格情報、シグナルマスク、プロセスグループ、共有メモリと接続の参照を子の記録に設定し、要求と終了を監視する。登録に失敗した場合は取得した参照を返す。
4. 親は受け取った PID と復帰用のレジスタを設定して子を開始する。子は呼出元以外の Thread に属する資格情報と FD 表を解放する。親には子 PID、子には 0 を返す。

同じアドレス空間を共有する Linux Thread は既存 Task に追加する。PID 名前空間と Workload は共通になる。スレッド生成には CLONE_VM、CLONE_THREAD、CLONE_SIGHAND、CLONE_FILES、CLONE_FS の組を要求する。

### exec

[Supervisor](../userland/lpr_supervisor/src/exec.c) は実行対象を開き、通常の exec とファイル属性を適用した exec の結果を比較する。単一スレッドのリーダーが位置独立 ELF を実行し、結果が同じで Permitted が増えなければ LPR が同じ Task でイメージを交換する。それ以外は Supervisor が同じ Job と Factory に新しい Task を作る。新しい要求端と終了監視を登録してから旧 Task を終了し、同じ PID の記録に新しい資格情報を結びつける。PID 1 を置き換えるときは、[セッションの監視処理](../userland/lpr_supervisor/src/session.c)が新しい Task の終了結果を取得し、起動元に返す。

`execveat` は相対パスの基準となるディレクトリ FD、または `AT_EMPTY_PATH` の実行対象 FD を FileD の引換券で指定する。`AT_SYMLINK_NOFOLLOW` は末尾のリンクを拒否する。`#!` 行に引数があるときは一つの引数としてスクリプト名の前に挿入し、インタプリタの実行権と属性を調べる。スクリプト自体の set-ID は適用しない。

<a id="exec-credentials"></a>
#### 実行ファイルと権限の遷移

Supervisor は呼出スレッドの資格情報と [FileD が開いた実行ファイル](filed.md#linux-exec)を組にして扱う。所有者、モード、file capability、マウントの属性とロードする内容を同じ参照から取得する。

1. 旧資格情報で ELF の実行を検査する。set-user-ID と set-group-ID が有効なら実効 UID と GID を所有者とグループに変える。グループ実行ビットのない set-group-ID は適用しない。nosuid と no_new_privs の下では set-ID と file capability を適用しない。
2. Linux capability を再計算し、実効 ID を保存 ID とファイルシステム用 ID に反映する。実 ID と補助グループは維持する。実 ID と実効 ID が異なるか、Permitted に新しいビットが加わるときに補助ベクトルの `AT_SECURE` を立てる。
3. 呼出元の FD 表から `FD_CLOEXEC` の付いた FD を除く。ファイル位置、別名、リソース上限、umask、作業ディレクトリ、シグナルマスクと無視するシグナルを引き継ぐ。
4. `KEEP_CAPS` を解除する。`no_new_privs` は維持する。ワーカーからの exec でも呼出元の資格情報を使い、新しい実行スレッドの TID は PID と同じになる。

**Task を交換するときの FD**　[引き継ぎ処理](../userland/personality/linux/src/inherit.c)は同じ記述を一度だけ送り、別名を元の番号に戻す。`RLIMIT_NOFILE` を後から下げても、既存の FD は有効なまま残る。

| 対象 | 引き継ぐ状態 |
|---|---|
| FileD | 同じ開いたファイルへの参照を新しい利用端に複製する |
| pipe、FIFO、UNIX ソケット | 入出力端、Supervisor 内の接続、共有される状態 |
| memfd、eventfd、timerfd、signalfd | Memory、カウンタ、期限、受信マスク |
| pidfd、inotify、仮想ファイル | 終了イベント、監視表と通知、open 時点の内容 |
| epoll | 対象の記述と登録時の番号、イベント、利用者データ、通知済みの状態。別名を戻してから購読を作り直す |

**実行ファイルの capability**　`security.capability` が持つ Permitted を Fp、Inheritable を Fi、実効化フラグを Fe とする。UID 0 の特例がない場合は [Linux の規則](https://man7.org/linux/man-pages/man7/capabilities.7.html)で次の値を求める。

```text
A' = set-ID による ID 変更または file capability があれば空集合、それ以外は A
P' = (I ∩ Fi) ∪ (Fp ∩ B) ∪ A'
E' = Fe が立っていれば P'、それ以外は A'
I' = I
B' = B
```

たとえば `CAP_NET_BIND_SERVICE` だけを Fp に持ち、Fe が立つ実行ファイルでは、B にそのビットがあれば起動時の E に入る。file capability を適用する際、Fe が立っているのに Fp の全ビットを取得できない場合は `EPERM` を返す。UID 0 に対するファイル側の集合の補正と、`NOROOT` でこの補正を止める処理は [commoncap](../kobox2/linux-sandbox/security/commoncap.c) に従う。

**SELinux の遷移**　`exec` に指定があればそのコンテキストを、空なら現在のドメインと実行ファイルの型からポリシーが選ぶ遷移先を使う。次の検査は [Linux の exec フック](../kobox2/linux-sandbox/security/selinux/hooks.c) と同じ主体と対象で行う。

| 場合 | 検査 |
|---|---|
| 同じドメインで実行 | 現在のドメインから実行ファイルへの `file:execute_no_trans` |
| ドメインを変更 | 旧ドメインから新ドメインへの `process:transition` と、新ドメインから実行ファイルへの `file:entrypoint` |
| `no_new_privs` または `nosuid` で許されない遷移 | 明示指定なら失敗。既定の遷移なら元のドメインで実行できるかを検査 |

[実行時の主体](../userland/lpr_supervisor/src/exec.c)は、Supervisor が開いた実行用ハンドルを使って [kobox2](../kobox2/linux-sandbox/kobox/boot/fs_selinux.c) が判定する。`#!` でインタプリタをたどる場合も、ドメインの選択には最初のスクリプトの型を使う。set-ID とファイル capability は最後の ELF から得る。Supervisor は旧 Task が渡したインタプリタと先頭の引数を[スクリプトの先頭行](../userland/lpr_supervisor/include/lpr_supervisor/script.h)と照合する。動的リンカの読み込みで追加のドメイン遷移は起こらない。

最初の PID 1 はプロファイルの主体で起動する。初期イメージに対してポリシーが別の主体を選ぶ場合は起動を拒否する。起動後にドメインを変更する exec では、新しいプログラムの補助ベクトルに `AT_SECURE=1` を設定する。

**新しい権限を受け取る Task**　自己 Task の EXEC を持つプログラムは、自分で用意した空間に移ることができる。そこで、権限の取得やドメイン変更を伴う exec では、Supervisor が同じ Workload 内に新しい Task を用意し、検査済みのイメージと初期 FD をそこに置く。旧 Task には新しい Task の MAP、起動権、変更後の利用端を渡さない。LPR から届く exec 完了通知だけでは権限を追加できない。

準備に失敗したら新しい登録と複製を解放し、旧 Task の FD と資格情報を維持する。Supervisor は ELF の属性を再確認し、同じ Job・Factory 内に作成した Task と専用端を監視する。旧 Task を停止して同じ PID の監視先を切り替えた後、新しい LPR の資格情報照会に応じる。親の wait や pidfd に旧 Task の終了は通知しない。切替後の復元失敗はその PID の終了になる。

### wait、終了、シグナル

- Task の WAIT で終了を検出し、INSPECT で結果を取得する。終了理由と CPU 時間を保存し、Task FD は早期に閉じる。Zombie は Linux の待機に必要な記録だけを持つ。
- 待機対象に一致する親へ結果を一度だけ渡す。待機者が消えたときは未配送の結果を残す。子がなく待てない場合と、子が実行中で WNOHANG を指定された場合を区別する。
- 通常の親が終了した場合は生存する子をセッション内の PID 1 に引き取らせる。PID 1 の終了はセッション停止の契機とする。
- シグナルは自セッションの PID、TID、プロセスグループから対象を絞り、資格情報と Linux の配送条件を確認する。Task への通知と強制終了の CONTROL は別々に扱う。

<a id="signal-permission"></a>
#### シグナルの送信権

他プロセスへの送信は送信元の実 UID または実効 UID と対象の実 UID または保存 UID の一致、`CAP_KILL`、同じ Linux セッション内の `SIGCONT` のいずれかを要する。`pidfd_send_signal` でも送信時の資格情報を使う。

**SELinux**　`process` クラスでシグナルの種類に応じた権限を検査する。他プロセスへの `kill(pid, 0)` は `signull` を検査して配送せずに返る。`SIGKILL`、`SIGSTOP`、`SIGCHLD` にはそれぞれ `sigkill`、`sigstop`、`sigchld` を使い、その他は `signal` を使う。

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
