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
サービスには専用の CALL 端を渡す。管理端から最初の登録を作る。root は管理端から、Supervisor は `IDENTITY` で発行した実行専用端から `FILE_EXEC` を使う。受付端の切断後も、そのクライアントの最後のファイルを閉じるまで資格情報を保持する。

`file_rights` に `IDENTITY` を指定された発行元は、UID/GID、補助グループ、Linux capability、umask を指定して新しい受付端を作れる。発行元には UID 0 を指定する権限もあるため、信頼するサービスだけに委譲する。`FILE_DERIVE` で作る利用端はファイル操作権だけを引き継ぐ。`FILE_NAMESPACE` で作る発行端は新しいルート内でさらに資格情報と名前空間を発行できる。既存ファイルの専用端点で受け付ける操作は、そのハンドルに対する読み書き、シーク、属性照会などに限定する。

[発行要求](../userland/filed/include/filed/derive.h)は補助グループの件数と読み取り専用の Memory を渡す。[FileD](../userland/filed/src/subscription.c) は登録時に資格情報をコピーして、実・実効・保存・ファイルシステム用の UID/GID、補助グループ、Permitted・Effective・Inheritable・Ambient と `securebits` を kobox2 に渡す。Linux スレッドが共有する `umask` はファイルの作成要求ごとに指定する。

FileD は受付端と個々のファイル端点を一つの [Subscription](kernel/subscription.md) に登録する。一度の取得上限は 16 件で、同時に開けるファイル数は FD 表と利用可能な予算で決まる。

<a id="selinux-admin"></a>
<a id="policy-query"></a>
### SELinux の照会端

root は `file_rights = ["POLICY"]` を指定して [Supervisor 用の照会端](../userland/filed/src/policy.c)を発行する。通常の利用端と並べて一つだけ渡せる。`POLICY` は他の操作権と組み合わせられず、libc の既定のファイル接続にもならない。

`FILE_CONNECT` で照会ごとの入出力に使う窓を用意する。この窓で受け付ける操作は `FILE_POLICY_QUERY` と `FILE_CLOSE`。通常ファイルの open、Direct Queue、資格情報の発行、ポリシーの更新はできない。

| 照会 | 入力 | 結果 |
|---|---|---|
| `POLICY_STATUS` | なし | 強制モードとポリシーの更新情報 |
| `POLICY_CONTEXT` | コンテキスト | Linux が検証した正式名 |
| `POLICY_CLASS` | クラス名 | クラス番号 |
| `POLICY_PERMISSION` | クラス名と権限名 | ビット位置 |
| `POLICY_ACCESS` | 主体、対象、クラス番号 | 許可ビットと監査情報、世代、フラグ |

FileD は要求を一度コピーし、クラス名と権限名が各一要素に収まることを検査する。照会先は root から発行された登録で見える `selinuxfs` に固定し、開いたファイルの種別も確認する。質問と応答に同じファイル記述を使い、一問ごとに閉じる。

### SELinux の管理端

root が `file_rights` に `IDENTITY` と `SELINUX` を指定した発行元は、[file_derive_selinux](../userland/filed/include/filed/derive.h) で管理権を持つ利用端を作れる。標準ポリシーでは UID 0、主体 `system_u:system_r:policy_admin_t` で [selinuxfs](kobox2-design.md#selinuxfs) の `load` と `enforce` を更新できる。照会には管理権を必要としない。

通常の `file_derive`、実行専用端、子の名前空間には `SELINUX` を引き継がせない。管理端で開いた `enforce` の FD を受け取っても、受信側の登録に管理権がなければ書き込めない。

ポリシーのように分割できない入力には [file_write_once](../userland/filed/src/direct.c) を使う。開いたときの利用端とハンドルを指定すると、Direct Queue の一つの要求で送る。要求と応答の合計がキューの領域に収まる必要がある。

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
## Linux プロセスのファイル操作

たとえばログインプログラムが UID 0 でログを開き、利用者の UID に切り替えた後も、その FD は同じファイルを指す。一方、同じパスを開き直すときは利用者の資格情報で検索する。FileD は、開いたファイルに残る情報と、今回の操作を依頼した主体を分けて保持する。

| 所有者 | 保持する状態 | 寿命 |
|---|---|---|
| 発行端 | 公開するルートとマウント、委譲できるファイル操作、資格情報を発行する権限 | 派生先を含む名前空間の参照がなくなるまでルートを保持 |
| Linux の利用端 | 登録元、主体、資格情報の世代、[kobox2 の資格情報](kobox2-design.md#vfs-credentials)への参照 | 同じ登録を使う要求が完了するまで |
| 開いたファイル | Linux の `struct file`、開いたときの資格情報と SID、アクセスモード、位置 | 複製、転送中の参照、写像を含む最後の参照まで |

[利用端の発行](../userland/filed/src/subscription.c)では、`IDENTITY` を持つ発行元が UID・GID、補助グループ、Linux capability とともに SELinux の主体と作成用のコンテキストを渡す。文字列はそれぞれ終端を含めて 256 バイト以内とする。kobox2 が[ストレージのポリシー](kobox2-design.md#selinux)で SID に変換し、解決できない登録は拒否する。発行された利用端から別のコンテキストを申告しても、要求の主体は変わらない。

### 資格情報を変更する

1. [Supervisor](lpr-supervisor.md#linux-credentials) は発行端から新しい資格情報を登録する。登録に失敗したら元の利用端を使い続ける。
2. fork した子や別スレッドを含め、旧登録を使う最後の参照が消えると、発行元が `FILE_REVOKE` で新規要求を止め、Direct Queue を切断する。旧ファイル端点には閉じる操作と引換券の発行だけが残る。
3. [native libc](../musl/pachaos/syscall/files.c) は既存 FD の初回操作で旧端点から一度だけ使える引換券を取得し、新しい利用端に渡す。FileD は発行元と操作権の一致を確認して同じ `struct file` を移す。パスを引き直さないため、削除済みのファイルも位置を保つ。

通常の RPC は受付端から、[Direct Queue](../userland/filed/src/dispatch/lane.c) は接続時の登録から主体を求める。両経路ともハンドルの所属と資格情報の世代を照合する。利用端から別のクライアント、以前の世代、任意の UID や SID を指定する要求は拒否する。通常の読み書きは開いたときのアクセスモードを使い、SELinuxが使用時に要求する検査は現在の呼出元について行う。

`access` は実 UID・GID、`faccessat2` の `AT_EACCESS` は実効 UID・GID で照会する。この照会専用の資格情報を他の要求と共有しない。`openat` や `renameat` にはファイルシステム用 UID・GID と補助グループを適用する。

<a id="linux-exec"></a>
### 実行ファイルと拡張属性

Supervisor は `FILE_DERIVE_EXEC` で呼出元の資格情報を指定し、[実行用にファイルを開く](../kobox2/linux-sandbox/kobox/boot/fs_exec.c)。kobox2 は実行権と `noexec` を検査する。`FILE_EXEC_ATTRIBUTES` はそのファイルの所有者、モード、サイズ、`nosuid` と `security.capability` を返す。[権限の計算](lpr-supervisor.md#exec-credentials)は Supervisor が行う。

Task を交換するときは Supervisor が ELF の `PT_INTERP` を読み、同じルートで動的リンカーを開く。継承する FD は `FILE_INHERIT` で新しい利用端に複製し、旧 Task と共有しない通信窓を渡す。FileD のない Capsule に持ち込んだ ELF からは追加の権限を得られない。

[拡張属性](../userland/personality/linux/src/xattr.c)はパス、末尾のリンク自体、開いた FD を指定して操作する。取得と列挙には STAT、設定と削除には SETATTR が必要になる。長さの照会はバッファサイズ 0 で行う。設定時はバイナリ値をそのまま渡し、空の値と属性の削除を区別する。

[kobox2 の VFS ポート](../kobox2/linux-sandbox/kobox/boot/fs_port.c)は呼出元の資格情報と対象マウントの ID マッピングを使う。FD で指定した対象は unlink 後も操作できる。`security.capability` の設定には `CAP_SETFCAP` が必要で、実行時にその属性を適用できるかはマウントの `nosuid` や呼出元の `no_new_privs` にも依存する。

### Capsule 間で開いたファイルを渡す

[`capsule run` と `capsule exec`](sessiond.md#capsule-control) で明示した通常ファイルには、[専用の引換券](../userland/filed/src/subscription.c)を使う。送信側は委譲用に複製した端点で `FILE_DELEGATE` を呼ぶ。受信側は PID 1 の利用端で `FILE_ACCEPT` を呼ぶ。FileD は操作権が一致する登録間で、発行元が異なる場合にも [kobox2 の受信検査](kobox2-design.md#file-receive)を行う。

受信側は開いてあるファイルの位置とアクセスモードを共有する。受信側の名前空間にファイルのパスや親ディレクトリは加わらない。書き込み用に開いた FD を渡すと、そのファイルへの書き込みも委譲する。読み取りだけを許す場合は読み取り専用で開いて渡す。

引換券は受信検査に失敗した場合も消費する。送信側が委譲用の端点を閉じれば未使用の券も失効する。資格情報の更新や exec のための `FILE_OFFER` と相互に交換できず、通常の継承には発行元の一致が引き続き必要になる。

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

### 私有写像と COW

[snapshot.c](../userland/filed/src/dispatch/snapshot.c) はキューのデータ領域に収まる私有写像を一度に読み込む。大きい範囲では、[kobox2](../kobox2/linux-sandbox/kobox/boot/fs_shared.c) がページフォルトの起きたページを Pager に供給する。

通常ファイルのページがキャッシュにないときは最大 16 ページを読み込む。直前の 2 ページが固定済みなら連続アクセスとみなし、先読みの上限を 128 ページに広げる。

読み取り専用のビューで連続アクセスが続くときは、読み込み済みの後続ページを含めて最大 16 ページを[一括で供給する](kernel/kernel-structure.md#pager-abi)。このための追加のディスク読み込みは行わない。端数ページは個別に処理する。後続ページの固定は予算の 4 分の 3 までとし、カーネルが受け取らなかった分の参照と課金はその場で戻す。

同じファイルの同じ範囲を読み取り専用で公開中なら、要求ごとに権限を検査してその Pager を再利用する。

[libc](../musl/pachaos/syscall/file_map.c) は読み取り専用 FD から私有写像を作る。書き込んだページはその Task のコピーになる。EOF を含む端数ページの残りはゼロで、マッピング作成時に EOF より後ろにあるページは匿名のゼロ領域にする。固定配置ではファイル部分と匿名部分を一括で置き換える。

### 実行セグメント

LPR が `FILE_RX` で実行ページを要求すると、kobox2 は現在の資格情報でマウントの `noexec` と SELinux の実行マッピング許可を確認する。FileD は [LPR と共通の検査処理](../userland/personality/linux/decoder/segment.c) で syscall 命令を書き換え、書き込み用の写像を外す。応答で渡す FD は zpoline 用に書き換えた実行コードの1本だけで、LPR はそのまま実行位置に写像する。

[Snapshot Cache](../userland/filed/src/snapshot_cache.c) は、ファイルシステム、inode、世代、変更番号、サイズが一致し、書き込み中でない内容を再利用する。実行コードは検査範囲の先頭と長さも一致した場合に限る。再利用時も実行許可を確認する。コードを含む保持上限は物理メモリの 1/8 で、キャッシュから外した後も利用者の写像は有効なまま残る。

### 共有写像の同期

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

[対話イメージの起動手順](build.md#busybox-を手元の端末から操作する) に従ってビルドし、[端末統合試験](../userland/personality/linux/tests/integration/terminal_test.py) を実行する。[mounts.c](../userland/personality/linux/tests/integration/mounts.c) は、同一ファイルに対する公開先別の権限、相対パスと絶対リンク、共有写像、fork 後の参照を検査する。端末側では別環境との共有と分離、再作成、二重 sandbox、起動失敗時の回収も確認する。

[FileD 単体のビルドと試験手順](../userland/filed/README.md)
