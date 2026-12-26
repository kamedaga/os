# termd — Linux の疑似端末をセッションに接続する

[termd](../userland/termd/native/service.c) は独立した Task で kobox2 のコンソール用 Linux を起動する。ひとつのインスタンスで複数の PTY を扱う。各 PTY は Linux の devpts 上にあり、行編集、エコー、入出力キュー、端末設定、画面サイズは Linux が管理する。

```text
UART ── Desktop ── master ══ termd ══ slave ── login
SSH 接続 A ─────── master ══ termd ══ slave ── shell A
SSH 接続 B ─────── master ══ termd ══ slave ── shell B
```

SSH の二つのシェルは同じ Supervisor を利用できる。[Supervisor](../userland/lpr_supervisor/src/pty.c) は `/dev/ptmx` を開くたびに termd へ PTY を要求する。`/dev/pts/N` の番号は Supervisor 内で割り当てる。制御セッション、前景プロセスグループ、所有者、モード、SELinux ラベルは PTY ごとに管理する。

動的に開いた端末は、open ごとのキーと寿命を通知する端点で識別する。dup、fork、exec、SCM_RIGHTS で引き継いだ最後の参照が閉じるとキーが失効する。Desktop から受け取る初期の slave は Supervisor の終了まで保持する。

## 端末とセッションの寿命

1. [Desktop](../userland/capsule/desktop.c) が ptmx ポートに OPEN を送る。termd は Linux で ptmx を開き、TIOCSPTLCK でロックを解除して TIOCGPTPEER で対になる slave を開く。
2. 返信は master の CALL と slave の CALL・TRANSFER を含む。端点の相手は固定される。要求には操作対象の Linux FD やセッション ID を含めない。
3. Desktop は master を保持し、slave を [sessiond](sessiond.md#capsule-control) に渡す。Supervisor は slave の CALL を受け取り、BIND で端末シグナルの通知先と初期ラベルを確認する。
4. [LPR](../userland/personality/linux/src/terminal.c) は Linux の標準入出力と `/dev/tty` の操作を呼出スレッドの要求端から Supervisor に送る。fork した子も同じ端末を使う。シェルを切り替えてもセッションの Job、Factory、端末設定は変わらない。
5. 各端点の最後の参照が消えると termd が対応する Linux FD を閉じる。両端が閉じたら管理情報を解放する。セッション全体を終了する操作は sessiond の STOP が受け持つ。

## 現在の対応範囲

[Linux 側の入口](../kobox2/linux-sandbox/kobox/boot/pty_service.c) は read、write、poll と固定長の ioctl を扱う。利用者のポインタは渡さない。両端を非ブロッキングで開き、Linux の poll が登録する待ち行列に通知先をつなぐ。master の通知はそれを保持するプロセスに、slave の通知は Supervisor を経由して各 LPR に届く。通知を消費してから状態を調べるため、確認と待機の間に届いた通知も端点に残る。対話試験の mux は選択中の master だけを読み、非選択側の出力は Linux のキューに残る。画面の再描画や履歴の保存は行わない。

## 端末から前景グループへのシグナル

Supervisor は slave に一度だけ BIND を送り、専用チャネルの SEND を渡す。termd は PTY ごとに kobox2 の Linux 内で中継スレッドを起動する。スレッドは setsid と TIOCSCTTY を使い、担当する端末から Linux のシグナルを受け取る。slave を閉じるときは中継スレッドが停止してから SEND を閉じる。

```text
Ctrl+Z → master A → Linux n_tty → 中継 A → SEND A → Supervisor A → 前景 PGID 2
         master B → Linux n_tty → 中継 B → SEND B → Supervisor B → 前景 PGID 2
```

特殊文字の解釈には Linux の termios が適用される。Ctrl+C と Ctrl+Z に対応する文字や ISIG の有効状態を mux が判定する必要はない。通知のビット 0 が入出力状態の変化を、それ以外のビットが対応するシグナル番号を示す。[Supervisor](lpr-supervisor.md) は受信時点の前景グループを自身の PID 空間で引き、対象を決める。同じビットへの複数の通知は受信までに一つにまとまる。読み取り可否は起床後に PTY へ問い合わせる。

### 制御端末の引き継ぎ

最初に slave を委譲された Supervisor はそれを `/dev/pts/0` に割り当てる。SSH のように同じ Supervisor で PTY を追加すると `/dev/pts/1`、`/dev/pts/2` と続く。`/proc/self/fd/0` と glibc の `ttyname` は、呼出元の標準入力が参照する slave の名前を返す。所有者、グループ、モードは Supervisor が slave ごとに記録する。開いている FD は `fchown` や `fchmod` の後も有効で、新たに slave を開くときは変更後の属性と呼出元の資格情報を照合する。

`/dev/tty` は呼出元の制御端末を指す。`setsid` に成功した子は標準入出力の FD を保持するが、制御端末のない状態で始まる。新しいセッションリーダーは `TIOCSCTTY` で slave を取得できる。別のセッションが保持している場合、引数 1 と Linux の `CAP_SYS_ADMIN` が必要になる。以降の端末シグナルは新しい SID の前景グループに届く。セッションリーダーの終了時には前景グループに SIGHUP を送り、SID と前景グループを解放する。

<a id="login-label"></a>
## 制御端末のラベル

[Supervisor](../userland/lpr_supervisor/src/terminal.c) は BIND した slave ごとに一つのラベルを持つ。初期値は `system_u:object_r:pty_t`。操作のたびに、呼出スレッドの現在のドメインからこのラベルへの `chr_file` 権限を [FileD の照会端](filed.md#policy-query)で検査する。termd の sandbox を通じて作った端末にも同じ規則を適用する。

| 操作 | 権限 |
|---|---|
| 起動時の端末接続、`/dev/tty` と `/dev/pts/0` の open | `open` |
| 読み出し、書き込み | `read`、`write` |
| 端末の設定、前景グループや SID の操作 | `ioctl` |
| 状態、属性、入出力の準備状態の照会 | `getattr` |
| 所有者・グループ・モードの変更 | `setattr` |

[`security.selinux` の操作](../userland/personality/linux/src/tty_label.c)では、`/dev/tty` は現在の制御端末を、`/dev/pts/0` と FD は制御端末を引き継いだ後も同じ slave を指す。ラベルの変更には、元のラベルへの `relabelfrom`、新しいラベルへの `relabelto`、新しいラベルから `devpts_t` への `filesystem:associate` が必要になる。検査中にポリシーが変わると `EAGAIN` を返し、元のラベルを保つ。

変更は既に開いた FD にも及ぶ。ログイン管理プロセスが利用者のセッションを閉じる際は、保存しておいた元のラベルを同じ手順で復元できる。対象の Supervisor が終了するとラベルも破棄される。別の PTY が同じ端末番号を使っても、そのラベルは引き継がない。

[起動と操作方法](build.md#busybox-を手元の端末から操作する)
