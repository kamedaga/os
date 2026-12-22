# termd — Linux の疑似端末をセッションに接続する

[termd](../userland/termd/native/service.c) は独立した Task で kobox2 のコンソール用 Linux を起動する。ひとつのインスタンスで複数の PTY を扱う。各 PTY は Linux の devpts 上にあり、行編集、エコー、入出力キュー、端末設定、画面サイズは Linux が管理する。

```text
PCI UART ── mux ┬─ master A ──┐             ┌── slave A ── LPR A ── shell A
                └─ master B ──┤   termd     ├── slave B ── LPR B ── shell B
                              │   kobox2    │
                              │  Linux PTY  │
                              └─────────────┘
```

## 端末とセッションの寿命

1. [起動側](../userland/personality/linux/native/tests/mux.c) が ptmx ポートに OPEN を送る。termd は Linux で ptmx を開き、TIOCSPTLCK でロックを解除して TIOCGPTPEER で対になる slave を開く。
2. 返信は master の CALL と slave の CALL・TRANSFER を含む。各端点の相手は固定される。要求には操作対象の Linux FD やセッション ID を含めない。
3. 起動側は master を保持する。[sessiond](sessiond.md) の CREATE に terminal=1 を指定し、slave と FileD 利用端を渡す。受渡し後に起動側の slave を閉じる。Supervisor は PID 1 に slave の CALL だけを渡し、端末シグナルの通知先を登録してから自分の slave を閉じる。
4. [LPR](../userland/personality/linux/native/terminal.c) は Linux の標準入出力と /dev/tty をこの端点に接続する。fork した子は同じ端点を継承する。シェルを切り替えてもセッションの Job、Factory、端末設定は変わらない。
5. 各端点の最後の参照が消えると termd が対応する Linux FD を閉じる。両端が閉じたら管理情報を解放する。セッション全体を終了する操作は sessiond の STOP が受け持つ。

## 現在の対応範囲

[Linux 側の入口](../kobox2/linux-sandbox/kobox/boot/pty_service.c) は read、write、poll と固定長の ioctl を扱う。利用者のポインタは渡さない。両端を非ブロッキングで開き、Linux の poll が登録する待ち行列に通知先をつなぐ。master の通知は mux に、slave の通知は Supervisor を経由して各 LPR に届く。通知を消費してから状態を調べるため、確認と待機の間に届いた通知も端点に残る。対話試験の mux は選択中の master だけを読み、非選択側の出力は Linux のキューに残る。画面の再描画や履歴の保存は行わない。

## 端末から前景グループへのシグナル

Supervisor は slave に一度だけ BIND を送り、専用チャネルの SEND を渡す。termd は PTY ごとに kobox2 の Linux 内で中継スレッドを起動する。スレッドは setsid と TIOCSCTTY を使い、担当する端末から Linux のシグナルを受け取る。slave を閉じるときは中継スレッドが停止してから SEND を閉じる。

```text
Ctrl+Z → master A → Linux n_tty → 中継 A → SEND A → Supervisor A → 前景 PGID 2
         master B → Linux n_tty → 中継 B → SEND B → Supervisor B → 前景 PGID 2
```

特殊文字の解釈には Linux の termios が適用される。Ctrl+C と Ctrl+Z に対応する文字や ISIG の有効状態を mux が判定する必要はない。通知のビット 0 が入出力状態の変化を、それ以外のビットが対応するシグナル番号を示す。[Supervisor](lpr-supervisor.md) は受信時点の前景グループを自身の PID 空間で引き、対象を決める。同じビットへの複数の通知は受信までに一つにまとまる。読み取り可否は起床後に PTY へ問い合わせる。

起動時の slave は Linux の標準入出力として継承される。setsid に成功した子はその FD を保持するが、元の制御端末の /dev/tty や前景グループ操作は使えなくなる。任意の devpts パスを開く操作や新しい制御端末の取得は未対応。

<a id="login-label"></a>
## ログイン中の制御端末（実装中）

一つの端末をログインプログラムと利用者のシェルが順に使う場合、[PAM のセッション処理](sessiond.md#linux-login)で slave の SELinux ラベルを変更できる。端末の参照は同じまま、変更後はシェルのドメインからその端末を使えるかが検査される。

1. LPR は制御端末を指すパスや FD に対する `security.selinux` の操作を、対応する slave の端点へ送る。termd はその端点から PTY を特定し、[Supervisor](lpr-supervisor.md#selinux-context) が登録した呼出元のコンテキストを使う。
2. ラベルの変更には元の型に対する `relabelfrom`、新しい型に対する `relabelto` と、ファイルシステムへの関連付けの許可が要る。[ストレージと端末の kobox2](kobox2-design.md#selinux) が別々に持つ SID の数値は共有しない。
3. ログイン管理プロセスは PAM セッションを閉じるときに同じ slave の元のラベルを復元する。既に破棄された PTY の番号が再利用されても、古い端点から新しい PTY には届かない。

[起動と操作方法](build.md#busybox-を手元の端末から操作する)
