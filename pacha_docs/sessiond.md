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
| 8 | PTY を作る端点（委譲した場合） | CALL、TRANSFER |
| 9 | FileD の発行端（委譲した場合） | CALL、TRANSFER |
| 10・11 | 子の sessiond の照会受信端と起動イメージ | RECV・WAIT と READ・TRANSFER |
| 12 | Linux 用のポリシー照会端 | CALL、TRANSFER |
| 13 | [netd](netd.md) の起動端。子では選択された名前空間の利用端 | CALL、TRANSFER。最上位は検査用に INSPECT も持つ |
| 14 | 子の sessiond が受け取る名前空間と LAN の作成端 | CALL、TRANSFER |

ネットワークが有効な場合だけ上記の端点を渡す。最上位は起動端から利用端、作成端、物理回線の出口を取得する。VPN を構成すると、その出口の FD も保持する。[仮想 LAN の接続端](netd.md#network-authority)は LAN を作った sessiond が名前を付けて保持する。子の sessiond は自分の LAN を作れる。親が保持する LAN の接続端や出口の FD は継承しない。

[ネットワークの一括構築](netd.md#network-topology)では、出口、LAN、Capsule のそれぞれに構成名と実行番号を記録する。`capsule network tree` と `capsule network down` の対象は、接続先の sessiond が呼出元の実効 UID で管理する資源に限られる。構成名は一括回収に使い、Job の親子関係や Factory の予算は各 Capsule の設定で決まる。

[子の起動処理](../userland/sessiond/src/launch.c)はプロファイルごとに指定された二つの上限の合計に、子 Factory の管理領域 4 KiB を加えて Session Factory を確保する。ページ上限は両者の合計。Supervisor が管理できる Job は自分の Workload Job に限る。Workload Factory には USE を渡す。

## 管理 IPC

[要求と応答](../userland/sessiond/include/session.h)は固定長。[session_call](../userland/sessiond/include/client.h) の戻り値は通信結果、応答の `status` は操作結果。使用していない欄はゼロで送る。添付する FD の数と権限は操作ごとに照合する。

| 操作 | 入力 | 成功時 |
|---|---|---|
| `SESSION_CREATE` | `profile` に最大47文字の登録名 | `id` と STARTING。Supervisor 起動後に返す |
| `SESSION_QUERY` | `id` | 現在の STARTING、RUNNING、STOPPING |
| `SESSION_STOP` | `id` | STOPPING。再要求しても終了期限は延長しない |
| `SESSION_PREPARE` | サービス付きプロファイルの名前 | サービスの準備完了後に `id` と PREPARED、利用端を返す |
| `SESSION_START` | 準備済みの `id`、標準入力、FileD 発行端 | STARTING。準備した環境に Supervisor を起動する |
| `SESSION_DESKTOP` | 最初の PTY の slave | 最上位の sessiond が選んだプロファイルの `id` と STARTING |

[Linux 用プロファイル](../userland/personality/linux/tests/integration/profiles.toml) では `init` に新 ABI 用 LPR、`program` に rootfs 上の絶対パス、`args` に追加引数を指定する。プログラム名は `argv[0]` になる。`uid` と `gid` は PID 1 の初期資格情報で、既定値はともに 1000。起動元は FileD の `file_rights` に `IDENTITY` を指定する。

同じプロファイルの `context` で [FileD の利用端](filed.md#linux-credentials)の主体を指定できる。省略時は `system_u:system_r:workload_t`。作成するファイルのコンテキストを明示する場合は `fscreate` を指定する。省略時はストレージのポリシーに従う。いずれも sessiond に組み込む設定で、Capsule の実行引数からは指定できない。

PID 1 の Linux capability は[プロファイル](../userland/sessiond/build.py)のビット集合で指定する。`cap_bounding` を省略すると、`desktop_entry` がある場合はその参照先の Bounding を使い、それ以外は Linux capability の全ビットを使う。`cap_permitted` の既定値は UID 0 なら Bounding と同じで、それ以外は空。`cap_effective` の既定値は Permitted と同じになる。Effective ⊆ Permitted ⊆ Bounding を満たさない設定はビルド時に拒否する。Inheritable と Ambient は空で開始する。

たとえば UID 0 のプロセスにグループとユーザーの切替だけを許す場合は、`cap_bounding = 0xc0` とする。`CAP_SETGID` と `CAP_SETUID` の二つが初期の Permitted と Effective にも入る。[通常の exec](lpr-supervisor.md#exec-credentials) で UID 0 に与えられる権限もこの範囲に収まる。

対話型の CREATE は `terminal=1` を指定し、[termd](termd.md) の slave（CALL・TRANSFER）と FileD 発行端（CALL・TRANSFER）をこの順で渡す。Linux の標準入出力は同じ slave を使う。master は起動したクライアントが保持する。

`terminal=0` の場合、`session_call_with_input` は標準入力（READ・WAIT・TRANSFER）、FileD 発行端（CALL・TRANSFER）の順で渡す。管理者が両方を選ぶ。Supervisor が子に渡す段階で TRANSFER を落とす。標準出力と標準エラーは sessiond から継承する。[管理プログラムの例](../userland/personality/linux/tests/integration/manager.c) では二つのシェルに別々のパイプを渡し、FileD の発行用端点を共有する。各 Supervisor が専用の利用端を発行する。

管理端の CALL を持つサービスはその sessiond 配下の全セッションを操作できる。ログイン管理者など信頼するサービスだけに付与する。ID は照合に使い、同じ管理端の寿命内で再利用しない。sessiond の再起動時に管理端も作り直す。古い ID を新しい端点で使ってはならない。

未知のプロファイルは INVALID、存在しない ID は CLOSED。予算の委譲に失敗すれば CREATE が QUOTA を返す。PID 1 の起動失敗は CREATE 成功後にも起こり得る。RUNNING を確認してから利用を始める。CREATE の返信に失敗した場合、sessiond は生成した枝を終了する。呼出側は通信失敗時に生成を自動再送しない。

<a id="capsule-control"></a>
## Linux シェルからの Capsule 操作

Desktop のシェルは最上位の sessiond、作成した Capsule のシェルはその環境に置いた [子の sessiond](../userland/sessiond/src/local.c) に管理要求を送る。`capsule tree` で表示できる範囲と `capsule destroy` で指定できる名前は、接続先を起点に決まる。

```text
Linux のスレッド ── 要求 ──→ Supervisor ── 資格情報と返信先 ──→ sessiond
       ↑                     │                                │
       │                     └─ FileD に fd:use を照会         │
       └─────────── 要求専用の返信端で結果と入出力 FD を受け取る ──┘
```

[Supervisor](../userland/lpr_supervisor/src/jobs.c) は管理要求の送信端を保持する。要求のたびに呼出スレッドの現在のドメインから `system_u:system_r:capsule_t` への `fd:use` を検査し、送信後すぐに次の要求を受け付ける。送信端がない環境からは要求を転送できない。

sessiond は接続先の範囲内で、実効 UID ごとに Capsule、仮想 LAN、VPN 出口、ネットワーク構成の名前を管理する。異なる利用者が同名の環境を作れる。同じ利用者なら別の端末からも自分の環境を操作できる。親から子へ `tree` を照会するときも同じ UID で絞り込む。物理出口は共有し、native の管理要求には Linux の UID 0 と独立した名前空間を使う。

[前景のコマンド](../userland/personality/linux/src/capsule.c)は、要求元の LPR が今回の Job の終了と入出力を待つ。端末からの起動では新しい PTY の master と現在の標準入出力をつなぎ、終了時に元の端末設定を戻す。パイプや端末なしの SSH コマンドでは、標準入力、標準出力、標準エラーにそれぞれ別のパイプを使う。[Desktop](../userland/capsule/desktop.c) は UART と最初の PTY の間を中継する。

root は [照会専用の接続](filed.md#policy-query)を FD 12 で渡す。子の sessiond へは再委譲できる形で、Supervisor へは FD 10 に CALL だけを渡す。Linux プロセスと追加サービスの入力には公開しない。最上位の PID 1 の初期ドメインは sessiond のプロファイルが指定する。

### 端末を占有せずにプロセスを起動する

`capsule exec --detach web /bin/server` は、既存の `web` 内でプログラムを起動し、Supervisor の準備通知を受けると呼出元へ戻る。サーバー自身の待受開始は別途確認する。標準入力は EOF で、前景 PTY と Capsule 管理要求の送信端は渡さない。`capsule stop web` で実行中のプロセスを終了し、`capsule destroy web` で環境ごと回収できる。

### 開いたファイルを一つ渡す

```sh
capsule create -c /workspace.yaml
capsule exec --fd=3 workspace /bin/sh -c 'cat <&3' 3</hello
capsule destroy workspace
```

`workspace` では `/hello` をパスで開けない。この例は外のシェルで開いた FD 3 を [明示的に委譲](filed.md#capsule-間で開いたファイルを渡す)し、内側のシェルが同じ番号から読む。`capsule run --fd=3 -c /workspace.yaml /bin/sh -c 'cat <&3' 3</hello` なら実行中だけ環境を作る。渡せるのは番号 3 以上の通常ファイル一つで、受信先に FileD が必要になる。ディレクトリ、端末、管理端は対象に含まれない。

<a id="linux-login"></a>
## Linux のログインとセッションの寿命

[対話端末](build.md#linux-login)には二つの起動方法がある。[通常の構成](../userland/personality/linux/tests/integration/console.toml)では UID・GID 1000 のシェルが PID 1 になる。[ログインする構成](../userland/personality/linux/tests/integration/login.toml)では、Desktop が一つの PTY を渡し、同じ環境で Linux の `/bin/login` が PID 1 として認証を始める。

```text
Desktop ── master ══ slave ── Supervisor
                              └── login  PID 1  UID 0     login_t
                                  └── sh         UID 1000  workload_t
                                      └── 利用者のコマンド
```

`desktop_entry = "login"` を指定すると、最上位の `SESSION_DESKTOP` だけがログイン用プロファイルを使う。指定先を名前で `SESSION_CREATE` することはできない。

### Capsule の起動資格情報

`capsule run`、`create`、`exec` では、[Supervisor](lpr-supervisor.md#exec-credentials) が呼出スレッドの資格情報を読み取り専用の Memory として起動設定に添付する。UID・GID の実・実効・保存・ファイルシステム ID、補助グループ、現在の SELinux コンテキストを引き継ぐ。CLI や YAML に利用者を指定する項目はない。

[sessiond](../userland/sessiond/src/deployment.c) は受け取った資格情報のコピーを起動先の Supervisor に渡す。FileD の接続にも同じ資格情報を使う。たとえば `guest` でログインすると、新しい Capsule 内でも `audio` と `video` に所属する。`tester` でログインすると、ネスト先でも UID・GID は 1002 になる。作業ディレクトリと `HOME` の初期値は Capsule 内の `/` になる。

Linux capability の Bounding は呼出元とシェル用プロファイルの共通部分に絞る。`capsule exec` や明示的な親を指定した起動では、作成時の Bounding も上限になる。呼出元と指定先のどちらかが `no_new_privs` を設定していれば起動先でも有効になる。[ログイン構成](../userland/personality/linux/tests/integration/login.toml)では、シェル用プロファイルの Bounding は `0x2000c9`、Permitted と Effective は空になる。

### アカウントの検索と認証

[ログイン用 rootfs](../userland/personality/linux/tests/integration/login_fixture.py)では glibc の NSS が `/etc/nsswitch.conf` の `files` に従って `passwd`、`group`、`shadow` を読む。Linux-PAM は `/etc/pam.d/login` からモジュールを読み込む。パスワードの照合とアカウントの期限検査は `pam_unix` が行う。誤入力時の再試行は `login` が管理する。ユーザー名とパスワードの照合に sessiond は関与しない。

| 段階 | プロセスと資源 |
|---|---|
| 起動 | `login` は UID 0、`login_t` で動く。FileD の利用端から `shadow_t` の `/etc/shadow` を読める。端末は `pty_t` |
| PAM セッション開始 | [pam_selinux](https://man7.org/linux/man-pages/man8/pam_selinux.8.html) が `seusers` と `contexts/default_contexts` から次の exec のコンテキストを選ぶ。slave は `guest_pty_t` になる |
| シェル起動 | `login` がグループを設定し、子が `setsid` と `TIOCSCTTY` で端末を引き継ぐ。UID を落とし、ホームへ移動してシェルを exec する |
| ログアウト | 親の `login` が子を回収し、PAM セッションを閉じる。次回 exec の指定と [slave のラベル](termd.md#login-label)が戻る。シェルの exec に失敗した場合にもこの処理が走る |

[ポリシー](../userland/personality/linux/tests/integration/login.cil)は `login_t` から `workload_t` への遷移に `shell_exec_t` のエントリーポイントを使う。UID の変更とドメインの変更は別々に起きる。シェルが自分で開き直した `/etc/shadow` は読めない。

初期の Linux capability は `CHOWN`、`FOWNER`、`SETGID`、`SETUID`、`SYS_ADMIN` に絞る。最後の一つは、既に親のセッションが持つ端末を子のセッションへ移すときに使う。シェルの permitted・effective・ambient は空になる。認証中のプロセスは Capsule の管理要求を送れない。シェルの exec で管理端を使えるドメインへ遷移すると、そのシェルから管理要求を送れる。

<a id="su-sudo"></a>
### ログイン後の su と sudo

[対話用の設定](../userland/personality/linux/tests/integration/login_fixture.py)では、`su` と `sudo` は root 所有の setuid 実行ファイルで、どちらも PAM の `pam_unix` で認証する。切り替え後のコマンドにも、実行時点のドメインと実効 UID による管理要求の判定が適用される。

| 操作 | 認証するアカウント | 起動先 |
|---|---|---|
| `su - tester` | 切り替え先の tester | tester の補助グループ、ホーム、環境変数を設定したログインシェル |
| `sudo /usr/bin/id` | 呼び出し元の guest | sudoers が許可したコマンドを UID 0 で実行する |

`su` と `sudo` のファイルには `auth_exec_t` が付く。[特権 exec](lpr-supervisor.md#exec-credentials) で認証プログラムが起動すると `workload_t` から `auth_t` に遷移し、`/etc/shadow` を参照できる。認証後にシェルやコマンドを実行すると `workload_t` に戻る。ここでは UID 0 でも `shadow_t` の読み取りは拒否される。

sudoers は引数なしの `/bin/id` と `/usr/bin/id`、引数を固定した `/bin/cat /root/probe` と `/bin/capsule tree` を許可する。呼出元の PTY をそのまま使うために `!use_pty` を指定する。`timestamp_timeout=0` により呼び出しごとにパスワードを照合する。

`sudo /bin/capsule tree` は接続中の sessiond から UID 0 の管理対象を列挙する。`su - tester` で開いたシェルは tester の環境を操作できる。元のシェルに戻ると guest の管理対象が再び見える。どちらの操作でも接続先の sessiond は変わらない。

`/dev.yaml` の FileD サンドボックスではマウントの `nosuid` と SELinux ポリシーにより、`sudo` の実行自体が拒否される。

### セッションの区切り

| 区切り | 作る操作 | 終わる契機 |
|---|---|---|
| sessiond の管理する環境 | `SESSION_DESKTOP` または `SESSION_CREATE` | STOP、PID 1 の終了、Supervisor の消失 |
| Linux のセッション | `setsid()` | 最後の所属プロセスの終了 |
| PAM のセッション | `pam_open_session()` | ログインを管理する側が `pam_close_session()` を呼ぶ |

対話イメージでは `login` が終了すると PID 1 が消え、Desktop が端末を閉じて停止する。[SSH の試験構成](../userland/personality/linux/tests/integration/ssh.toml)では一つの Dropbear が PID 1 として常駐する。接続ごとに公開鍵で認証し、対話接続にはそれぞれ [PTY](termd.md) を割り当てる。一つのシェルからログアウトしても、他の接続と作成済みの Capsule は残る。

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

[プロファイル](../userland/sessiond/tests/profiles.toml)に静的な native ELF または C ソース、監督用と実行用のバイト・ページ上限を指定する。`ready_timeout_ms` と `stop_timeout_ms` は省略時に各 2000 ms。ビルド時に Supervisor と初期プログラムを sessiond.elf に埋め込む。プロファイル名で起動する場合、初期プログラムはビルド時に選んだものに固定される。

[root の配線例](../userland/sessiond/tests/sessions.toml)では `sessions` の予算を持つサービスに FD 5・6 を予約し、FD 7 に管理端を配置する。試験用の起動構成は動的生成、同一構成の並行実行、予算不足、準備期限、個別停止を検査する。[障害試験](../userland/sessiond/tests/recovery.toml)では準備通知の読み出し時に sessiond を異常終了させ、再起動と全ページの回収を検査する。通常の起動構成には試験用のプロファイルを含めない。
