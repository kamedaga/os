# FileD — ファイルとクライアントの管理

システムの FileD はストレージを所有し、kobox2 の Linux VFS を通じてファイル操作を提供する。[root](root-service.md) は管理端でサービスを登録し、専用の呼出端を渡す。Capsule 内の [sandbox FileD](../userland/filed/src/sandbox.c) は委譲された範囲からマウント名前空間と利用端を発行する。ストレージドライバと VFS は全環境で共有する。

## Capsule から見えるファイル

[sessiond](sessiond.md) が渡せる FileD の発行端を起点にする。`direct` はその環境を共有し、`none` は FileD の接続を渡さない。`sandbox` では YAML でルートと追加のマウントを指定する。以下は[対話イメージの workspace.yaml](../userland/capsule/workspace.yaml) である。

```yaml
name: workspace
services:
  filed:
    mode: sandbox
    policy:
      root: {tmpfs: true, size: 4MiB}
      mounts:
        /bin:  {bind: /bin, read_only: true}
        /lib:  {bind: /lib, read_only: true}
        /work: {bind: /scratch}
        /view: {bind: /scratch, read_only: true}
        /tmp:  {tmpfs: true, size: 8MiB}
```

この例では空のルートに実行環境と作業領域を配置する。委譲元の `/scratch` が二つの場所から見える。`/work` に書いた内容は委譲元と `/view` からも読める。`/view` 自体は読み取り専用で、ここからの作成・更新・削除・名前変更は `EROFS` になる。読み取り専用の bind でも、別の書き込み可能な経路からの変更は見える。

```sh
capsule create -c /workspace.yaml
capsule exec workspace /bin/sh
echo hello >/work/note
cat /view/note
echo denied >/view/note
echo local >/tmp/note
exit
capsule exec workspace /bin/cat /tmp/note
capsule destroy workspace
cat /scratch/note
```

| 指定 | 内容と寿命 |
|---|---|
| `bind: /path` | 委譲元のディレクトリと下位マウントを公開する。書き込みは元に残る。 |
| `tmpfs: true` | 空のファイルシステムを作る。環境ごとに内容が独立する。 |
| `overlay: /path` | 元のディレクトリを下層、専用 tmpfs を上層とする OverlayFS。上層への変更や削除は委譲元に反映されない。下位マウントがある下層は拒否する。[設定例](../userland/capsule/tests/overlay.yaml) |
| `read_only: true` | そのマウントと取り込んだ下位マウントを書き込み禁止にする。後から追加するマウントは個別に指定する。 |
| `size: 8MiB` | tmpfs または OverlayFS の上層の容量上限。正の MiB 単位で既定は 16 MiB。消費先はストレージ側の Linux のメモリで、Capsule の Factory とは別に管理する。 |

`policy.read_only: true` は `root: {bind: /, read_only: true}` の短縮形。`mounts` は最大 10 件で記述順に重ねる。公開元は委譲元のルート、公開先は新しいルートからの絶対パスで、それぞれ 127 バイトまで。空の要素、`.`、`..`、公開先のシンボリックリンクは使えない。書き込み可能な tmpfs ルート直下では不足する公開先を自動作成する。それ以外の公開先は既存ディレクトリを使う。

### 発行とパス解決

1. [sessiond](../userland/sessiond/src/deployment.c) は起動プロファイルの UID・GID とマウント設定を sandbox FileD に渡す。FileD は `FILE_NAMESPACE` の受信端から委譲元を決める。
2. [kobox2](../kobox2/linux-sandbox/kobox/boot/fs_namespace.c) が `CLONE_NEWNS` で専用のマウント名前空間を作り、伝播を private にする。公開元は指定された資格情報で解決し、取得したディレクトリを固定してマウントする。失敗時は構築途中の名前空間を解放し、Capsule を公開しない。
3. sandbox FileD は上位の発行端を閉じる。以降は新しい名前空間で資格情報を派生させるか、さらに子の名前空間を作る。子の sessiond が `direct` を選んでも、受け取った発行端から見える範囲を共有する。外部の sessiond が自分の発行端を明示的に委譲する場合、Job の親子関係だけでは公開範囲は決まらない。
4. [lpr_supervisor](../userland/lpr_supervisor/src/credentials.c) は資格情報に応じて利用端を取得する。各利用端の [VFS ポート](../kobox2/linux-sandbox/kobox/boot/fs_service.c) は同じルートを参照する。通常の RPC と Direct Queue は同じマウントを使う。絶対リンクや `openat` の `..` も Linux VFS がこのルートで解決する。

同じ Capsule への `exec` や `fork` は一時領域を共有する。最後の参照が解放されると tmpfs と OverlayFS の上層は消える。`capsule exec` の実行ファイルは実行先の FileD で開く。接続がないときは CLI が ELF と必要なインタプリタを渡す。

マウントが制御するのは FileD によるパス解決である。別途委譲されたオープン済み FD と、LPR が合成する `/proc` や `/dev` などの項目はそれぞれの提供元が扱う。

## ストレージの公開情報

システムの FileD は[委譲された PCI 関数](../userland/filed/src/storage_discovery.c)のアドレスと構成空間の識別情報を、kobox2 の起動前に読み取る。マウント後に /sys の一時ファイルシステムへ vendor、device、class、revision、uevent を作り、最後に /sys/bus/pci/devices から相対リンクを張る。クライアントが取得するのは属性ファイルで、PCI 構成空間の操作権限は渡らない。公開に失敗した場合は診断を出してファイルサービスを続行する。作成済みの属性はアンマウント時に破棄される。

## 起動と接続

[起動構成](../userland/storage_boot/tests/boot.toml) の `uses` で FileD を指定すると、root がそのサービスを登録し、専用の呼出端を委譲する。親は端点番号を補助ベクタの `AT_PACHA_FILED` に設定する。native libc はコンストラクタで番号を読み取るので、アプリは最初から `open` を呼べる。

```toml
uses = [{ from = "filed.files", fd = 9, rights = ["CALL"], file_rights = ["GETDENTS", "REMOVE", "RENAME"] }]
```

`rights` は端点の操作権限。`file_rights` は通常の検索・読取・書込・作成・属性取得に追加するファイル操作で、ディレクトリ列挙、削除、名前変更、属性変更を個別に指定できる。SETATTR はモード・所有者・時刻の変更に使う。操作時にはクライアントの資格情報も検査する。名前変更には REMOVE と RENAME の両方が必要になる。実行ファイルを読むための `loader` 指定だけでは利用端は渡らない。

[ビルダー](../userland/root/build.py) は構成からビルドする C プログラムに必要なクライアントをリンクする。別途 ELF を作る場合は `link(..., files=True)` で組み込む。

```text
接続・open・dup・写像・close    アプリの libc ──→ FileD ──→ kobox2
専用キューでの read・write 等   アプリの libc ←───────────→ kobox2 VFS
```

通常の open ごとに専用端点と 16 KiB の共有領域を受け取る。root が管理端から実行用 ELF を連続して読み出す場合は 256 KiB の窓を要求できる。各読取りはストレージ側の転送領域に収まる長さに制限される。open と dup の返信には同じ利用者のキューで使えるハンドルも入る。libc は最初のデータ要求で Task ごとに専用キューを一つ開き、応答の取得までキューを排他する。接続できない場合は FileD の通常セッションを使う。送信後の失敗では二重書き込みを避けるため要求を再送しない。

FileDの管理端は `provides` で `file_manager = true`、FD 7、RECV・WAITを指定する。
rootはこの端点を保持し、`uses` ごとにFileDへクライアント登録を依頼する。
サービスには専用の CALL 端を渡す。最初の登録と、root がサービスを読み込むための専用操作 `FILE_EXEC` は管理端に限る。受付端の切断後も、そのクライアントの最後のファイルを閉じるまで資格情報を保持する。

`file_rights` に `IDENTITY` を指定された発行元は、UID/GID、補助グループ、umask を指定して新しい受付端を作れる。発行元には UID 0 を指定する権限もあるため、信頼するサービスだけに委譲する。`FILE_DERIVE` で作る利用端はファイル操作権だけを引き継ぐ。`FILE_NAMESPACE` で作る発行端は新しいルート内でさらに資格情報と名前空間を発行できる。既存ファイルの専用端点で受け付ける操作は、そのハンドルに対する読み書き、シーク、属性照会などに限定する。

FileD は受付端と個々のファイル端点を一つの [Subscription](kernel/subscription.md) に登録する。一度の取得上限は 16 件で、同時に開けるファイル数は FD 表と利用可能な予算で決まる。

## 要求を追う

1. [main.c](../userland/filed/src/main.c) から [runtime.c](../userland/filed/src/runtime.c) と [volume.c](../userland/filed/src/volume.c) を呼ぶ。
   kobox2 の起動と停止は storage_boot と共通の kobox2_owner に任せる。
2. [subscription.c](../userland/filed/src/subscription.c) の `dispatch` は受信端点ごとに処理を選ぶ。
   root が管理端で登録を要求すると、[identity.c](../userland/filed/src/dispatch/identity.c) が
   資格情報を登録し、root は発行された呼出端をサービスに渡す。
3. [client.c](../userland/filed/src/client.c) がファイルごとの端点と共有領域を取得する。
   [relay.c](../userland/filed/src/relay.c) が要求を検査し、[storage.c](../userland/filed/src/storage.c) が
   kobox2 の要求に変換する。実行用ファイルと通常ファイルでは使うキューが異なる。
4. 明示的な close と端点の切断は `retire` で合流する。明示的な close では
   先にストレージの結果を返信する。二重 close は `file->opened` で防ぐ。

## クライアントとハンドル

- [client.h](../userland/filed/include/filed/client.h) の `file_open` は絶対パスを受け取る。
  `file_openat` は同じ利用者のディレクトリハンドルを起点に相対パスも扱う。
  `file_dup` は同じ読み取り位置を持つ複製に、独立した端点と転送窓を割り当てる。
  Task 間では `file_send` で複製を送り、受信側は `file_import` 後に受信箱を解放する。
  このネイティブ API の複製は送信元の資格情報に紐づく。受信側にはファイル操作に必要な権限だけが届く。
- [session.h](../userland/filed/include/filed/session.h) の `file_exchange` は `file_session` で開いた
  端点を使う。kobox2 の通常操作に対応し、相対パスの OPENAT2 ではディレクトリの
  ハンドルを指定する。要求と返信はそれぞれヘッダ込みで 16 KiB まで。
  得たハンドルは通常操作の CLOSE で返し、最後に `file_close` で端点を閉じる。
  ハンドルの所有者は登録済みクライアントなので、同一クライアントの専用キューからも使える。
- 管理者は `file_register_id` で端点と ID を受け取れる。資格情報を更新するときは
  管理端で開いたセッションから CLIENT_CREDENTIALS を送り、ID、登録時の主体番号、
  現在より大きい資格情報世代、および新しい権限と資格情報を指定する。
- [direct.h](../userland/filed/include/filed/direct.h) の `file_direct_open` は専用キューと通知端を取得する。
  [lane.c](../userland/filed/src/dispatch/lane.c) が登録と切断を担当する。`file_direct_call` の要求には
  binding の client、credential、config.generation を使う。各キューで同時に呼べるのは一つ。
  `file_direct_close` は kobox2 の RELEASED を待ってから共有領域を外す。

<a id="linux-credentials"></a>
## Linux プロセスのファイル操作（実装中）

たとえばログインプログラムが UID 0 でログを開き、利用者の UID に切り替えた後も、その FD は同じファイルを指す。一方、同じパスを開き直すときは利用者の資格情報で検索する。FileD は、開いたファイルに残る情報と、今回の操作を依頼した主体を分けて保持する。

| 所有者 | 保持する状態 | 寿命 |
|---|---|---|
| 発行端 | 公開するルートとマウント、委譲できるファイル操作、資格情報を発行する権限 | 派生先を含む名前空間の参照がなくなるまでルートを保持 |
| Linux の利用端 | 登録元、主体、資格情報の世代、[kobox2 の資格情報](kobox2-design.md#vfs-credentials)への参照 | 同じ登録を使う要求が完了するまで |
| 開いたファイル | Linux の `struct file`、開いたときの資格情報と SID、アクセスモード、位置 | 複製、転送中の参照、写像を含む最後の参照まで |

### 資格情報を変更する

1. [Supervisor](lpr-supervisor.md#linux-credentials) は `IDENTITY` を持つ発行端で、変更を許可したスレッドの UID・GID、補助グループ、Linux capability、SELinux コンテキストを登録する。補助グループは発行時に全件を取り込み、利用端の各要求には添付しない。
2. FileD は発行元のルートと操作権を維持し、新しい資格情報で使う受付端とハンドルの対応を準備する。開いているファイルは同じ記述を参照する。再びパスを解決すると、既に削除されたファイルや差し替えられたファイルで意味が変わる。
3. 新しい登録に切り替えると、旧世代の受付端、ファイル端点、Direct Queue からの新規要求を拒否する。切替前に受理した要求は確保済みの資格情報で完了する。別のスレッドや fork した子が独立して持つ登録は維持する。準備が失敗した場合、元の登録を使い続ける。

通常の RPC は受付端から、[Direct Queue](../userland/filed/src/dispatch/lane.c) は接続時の登録から主体を求める。両経路ともハンドルの所属と資格情報の世代を照合する。利用端から別のクライアント、以前の世代、任意の UID や SID を指定する要求は拒否する。通常の読み書きは開いたときのアクセスモードを使い、SELinux が使用時に要求する検査は現在の呼出元について行う。

`access` は実 UID・GID、`faccessat2` の `AT_EACCESS` は実効 UID・GID で照会する。この照会専用の資格情報を他の要求と共有しない。`openat` や `renameat` にはファイルシステム用 UID・GID と補助グループを適用する。

<a id="linux-exec"></a>
### 実行ファイルと拡張属性

Linux の `execve` では、Supervisor が対象の利用端に対応するマウントで[実行用にファイルを開く](../kobox2/linux-sandbox/kobox/boot/fs_exec.c)。実行権、`noexec`、`nosuid`、所有者、モード、`security.capability` と SELinux のラベルを同じ参照で調べる。`noexec` なら実行を拒否する。`nosuid` は [exec 時の資格情報の計算](lpr-supervisor.md#exec-credentials)に渡す。

ELF の `PT_INTERP` やスクリプトのインタプリタも実行先のルートで開く。ロードが終わるまで検査済みの内容の変更を防ぎ、ラベルやポリシーの変更で判定が古くなった場合は確定前に判定し直す。FileD のない Capsule に CLI が持ち込む ELF には、ファイルの所有者、set-ID、file capability、遷移先を証明する参照がない。持ち込んだ内容から追加の権限は得られない。

`getxattr`、`listxattr`、`setxattr`、`removexattr` とその `l`、`f` 形式は、パスの末尾のリンクをたどるか、既存ハンドルを使うかを区別する。`security.capability` の設定には Linux の `CAP_SETFCAP`、`security.selinux` の変更にはラベルの付け替えの検査がある。どちらも FileD の属性変更権と書き込み可能なマウントを要する。

<a id="linux-receive"></a>
### SCM_RIGHTS でファイルを受け取る

`SCM_RIGHTS` で受け取る対象は既に開いたファイルである。受信者のルートから同じパスが見えるかどうかは、受信を許可する根拠にならない。受信者向けのハンドルを作るとき、[Supervisor](lpr-supervisor.md#scm-receive) と FileD は次の順で参照を渡す。

```mermaid
sequenceDiagram
    participant R as 受信側の LPR
    participant S as Supervisor
    participant F as FileD
    participant K as kobox2
    R->>S: recvmsg
    S->>F: 転送中の参照と受信先の登録
    F->>K: TRANSFER_DUP
    K->>K: 受信者の資格情報で security_file_receive
    alt 受信を許可
        K-->>F: 同じファイルを指す受信者用ハンドル
        F-->>S: 受信者の操作端と共有窓
        S-->>R: FD を受け渡す
    else 受信を拒否
        K-->>F: 許可エラー
        F-->>S: 複製なし
        S-->>R: 本文と許可済みの FD、MSG_CTRUNC
    end
```

たとえば A が開いて B に送り、B が C に転送すると、[SELinux の `fd:use`](kobox2-design.md#file-receive) は C と最初に開いた A の SID を使う。B が受信できたことは C の許可を意味しない。複製の途中で受信先が消えた場合は、作成したハンドルと操作端を FileD が回収する。

Linux の利用端からこの検査を通らない `file_send` で別の主体に複製を渡すことはできない。転送しても受信者が持つ発行端、パス検索のルート、他のハンドルの権限は変わらない。

## ファイル写像

[shared.c](../userland/filed/src/dispatch/shared.c) は書き込み可能な共有写像に読み書き両方の権限を要求する。
条件を満たす場合に kobox2 から共有写像の FD を受け取り、応答の連番、
ハンドルと権限を照合する。ページ供給は kobox2 の Pager が担当する。
[snapshot.c](../userland/filed/src/dispatch/snapshot.c) は小さな私有写像に対して変更情報を確認し、
検証できた内容を [Snapshot Cache](../userland/filed/src/snapshot_cache.c) に保持する。
キューのデータ領域より大きくファイル内に収まる私有写像は、読取り専用の
Pager 付きメモリを COW で使う。キャッシュ容量の上限はキューのデータ領域と同じ。

共有写像には libc が同期用の複製を保持する。元の FD を閉じた後も `msync(MS_SYNC)` は範囲に重なるファイルごとに fsync を要求する。部分解除や匿名写像への置換では対応するページだけを記録から外す。Pager に貸出中のページを DMA 用に固定できない場合、[ストレージアダプタ](../userland/kobox2_adapter/device_dma.c) は装置が読むデータを一時メモリにコピーする。

## 変更時に保つ条件

- 受付端と、その端から開いたファイルが参照する資格情報は、最後の参照を失うまで保持する。新しい要求を受け付ける世代は登録ごとに管理する。
- 購読の cookie は channel を指す。同じバッチに別の端点の通知が残り得るため、
  受付端の切断処理でファイルの channel をまとめて解放しない。
- `rt->actor` は現在処理中の要求だけに有効。単一のディスパッチャが同期的に処理する。
  非同期化する場合は要求ごとに主体を保持する必要がある。

## 停止

root が利用者を停止して管理用の呼出端を閉じると、FileD は残ったハンドルを整理し、[kobox2](kobox2-design.md) の停止を待つ。書き戻し、アンマウント、装置の解放までが所有者の責任になる。

## 試験

[対話イメージの起動手順](build.md#busybox-を手元の端末から操作する) に従ってビルドし、[端末統合試験](../userland/personality/linux/native/tests/terminal_test.py) を実行する。[mounts.c](../userland/personality/linux/native/tests/mounts.c) は、同一ファイルに対する公開先別の権限、相対パスと絶対リンク、共有写像、fork 後の参照を検査する。端末側では別環境との共有と分離、再作成、二重 sandbox、起動失敗時の回収も確認する。

[FileD 単体のビルドと試験手順](../userland/filed/README.md)
