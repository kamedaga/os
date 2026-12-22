# kobox2 — ストレージの所有とファイル操作

[storage_boot](storage-boot.md) と [FileD](filed.md) は [kobox2_owner](../userland/kobox2_owner/) を通して同じストレージ起動処理を使う。ストレージの Linux ドライバとファイルシステムはサンドボックスで動く。PachaOS のカーネルは [Device FD、IRQ、DMA](kernel/device.md) を管理する。

## 起動に必要なもの

[volume.c](../userland/kobox2_owner/volume.c) は BootFS からストレージパッケージ、メモリとキューの設定、ルートボリュームの識別情報を取得する。対象は `/etc/pacha/root-partuuid`、`/etc/pacha/root-uuid`、`/etc/pacha/root-fstype` で指定する。装置の選択と、装置内のどのファイルシステムをマウントするかは別々に決める。

| 担当 | 責務 |
|---|---|
| [パッケージ](../userland/kobox2_owner/storage_package.c) | 実行に必要なイメージとモジュールの準備、参照の解放 |
| [ストレージセッション](../userland/kobox2_owner/storage_session.c) | サンドボックスの起動、装置の引き渡し、停止処理 |
| [アダプター](../userland/kobox2_adapter/) | ネイティブ Task と Linux 実行環境の間のメモリ、割り込み、DMA、通知 |
| [VFS](../userland/kobox2_owner/vfs.c) | ファイルシステム要求と応答の受け渡し |
| [キュー](../userland/kobox2_owner/storage_queue.c) | 共有領域とチャネルの準備、ファイル操作の伝送 |

## 管理用とデータ用の経路

storage_boot は単発の管理要求で root.elf を読み出し、要求ごとにキューを解放する。FileD では通常の読み書きのためにデータ用のキューも開き、管理用の端点と分ける。FileD のクライアントは、登録した主体と資格情報に結びついたハンドルを使う。

<a id="selinux"></a>
## ストレージの SELinux ポリシー

一つのストレージ用 Linux が一つのポリシーと、コンテキストを security ID（SID）に対応付ける表を持つ。この Linux に接続する全ての FileD は同じポリシーを使う。マウント名前空間を分けると見えるパスが変わる。同じ inode を二つの Capsule に bind mount しても、ディスク上の `security.selinux` は共通である。

たとえば、同じディレクトリを A に読み書き可能、B に読み取り専用で公開できる。A からの作成にはディレクトリへの書き込みと SELinux の作成許可が要る。B では同じ UID、同じドメインでも読み取り専用マウントへの作成はできない。

### 起動とラベル

[ストレージの構成](../kobox2/linux-sandbox/kobox/manifest/profiles/storage.config)では [SELinux の依存項目](../kobox2/linux-sandbox/security/selinux/Kconfig)に合わせて `SECURITY`、`SECURITY_NETWORK`、`AUDIT`、`NET`、`INET` と `SECURITY_SELINUX` を有効にし、起動する LSM に `selinux` を含める。ext4 は `EXT4_FS_SECURITY` を使ってセキュリティ属性を扱う。

[マウント処理](../kobox2/linux-sandbox/kobox/boot/fs_mount.c)がディスクの UUID を照合した後、[初期化処理](../kobox2/linux-sandbox/kobox/boot/fs_selinux.c)が rootfs の `/etc/selinux/kobox/` から `enforce` とバイナリの `policy` を読み込む。FileD が所有者を引き継ぐ時点では、マウントとポリシーの両方が有効になっている。

| 起動時の設定 | VFS での扱い |
|---|---|
| `1` と改行（既定） | enforcing。SELinux が拒否した操作は実行しない |
| `0` と改行 | permissive。SELinux の拒否を監査に記録する。FileD の操作権、マウント属性、Linux の所有者・モードによる制限は引き続き適用する |

[標準ポリシー](../userland/filed/policy/storage.cil)では Linux の起動主体を `kernel_t`、ネイティブサービスの既定の主体を `service_t`、Linux プロセスの既定の主体を `workload_t` とする。起動主体を利用端へ発行することはできない。全てのマウント名前空間でモードを共有する。稼働中の変更はその場で反映され、再起動時は rootfs 上の設定から始まる。

[イメージ作成時](build.md#linux-セッションの起動試験)に `/etc` に `etc_t`、`/etc/selinux` とその下の `kobox`、`policy`、`enforce` に `policy_t` を設定する。enforcing では利用端から設定を書き換えたり、親ディレクトリごと入れ替えたりできない。初期化処理はモード、ポリシー、既定の主体、これらのラベルのいずれかが不正なら利用端を発行する前に停止する。

既存の inode のラベルは VFS が取得する。標準ポリシーではラベルのない通常のファイルに `file_t` を使う。新しいファイルの型は作成主体、親ディレクトリ、種類、名前から決まる。`fscreate` を指定すると、主体の `process:setfscreate` と作成先での `create`、`filesystem:associate` が必要になる。

監査ログの `scontext` は要求に使った主体、`tcontext` は対象、`tclass` は対象の種類を表す。`pid` と `comm` は kobox2 内で要求を実行した Linux ワーカーのものなので、LPR 側のプロセス番号とは異なる。

<a id="vfs-credentials"></a>
### VFS が使う資格情報

ストレージの ext4 は `CONFIG_EXT4_FS_SECURITY=y` で構築する。[実行ファイルの照会](../kobox2/linux-sandbox/kobox/boot/fs_exec.c)では、実行用ハンドルが保持するファイルとマウントの ID マッピングを使う。所有者とモードを読み、set-ID が有効なマウントでは `get_vfs_caps_from_disk` で file capability を取り出す。結果を受け取った [Supervisor](lpr-supervisor.md#exec-credentials) が実行後の資格情報を計算する。

[FileD の登録](filed.md#linux-credentials)ごとに [fs_service.c](../kobox2/linux-sandbox/kobox/boot/fs_service.c) が Linux の `struct cred` を組み立てる。ワーカーが最後に処理した要求や、起動時に持っていた権限を次のクライアントへ引き継がせない。

| 入力 | 登録時の扱い |
|---|---|
| UID・GID、補助グループ | Linux の ID に変換し、全件を検証して `group_info` を作る。マッピングのない ID は拒否する |
| Linux capability、`securebits` | ビットの範囲、Effective ⊆ Permitted、Ambient ⊆ Permitted ∩ Inheritable を検証する。通常の VFS 操作は Effective を使う |
| SELinux コンテキスト | ローカルのポリシーで解決し、[`set_security_override_from_ctx`](../kobox2/linux-sandbox/kernel/cred.c) でワーカーがその主体として処理できるか検査する |
| `fscreate` | 主体の設定で作成用の指定が初期化されるため、その後に検査済みの指定を設定する |

`kernel_service:use_as_override` はワーカーが依頼を代行するための許可である。プログラムの [exec による遷移](lpr-supervisor.md#exec-credentials)や `setexeccon` の許可は別に検査する。Bounding と `no_new_privs` は Supervisor が呼出スレッドの値を保持し、次の exec の判定に使う。

[VFS ポート](../kobox2/linux-sandbox/kobox/boot/fs_port.c)は要求を受理した時点の登録を参照し、`override_creds` から `revert_creds` までの間に対象の処理を行う。早期終了とエラーでもワーカーの資格情報に戻す。専用キューの要求も同じ VFS ポートで処理する。

<a id="file-receive"></a>
### 受け取るファイルの検査

[FileD からの転送](filed.md#linux-receive)では `KB2_FILESYSTEM_OP_TRANSFER_DUP` が送信元のファイルと受信先の登録を参照する。送信元の `job->cred` で転送する記述を特定し、受信先の `job->target_cred` に切り替えて `security_file_receive(file)` を呼ぶ。許可を得てから `fs_install` で受信先の表に入れる。

[Linux の SELinux フック](../kobox2/linux-sandbox/security/selinux/hooks.c)は次の二つを検査する。

| 対象 | 受信者に必要な許可 |
|---|---|
| 開いたファイル記述 | 受信者と記述に記録した SID が異なるとき、記述の SID に対する `fd:use` |
| ファイルの inode | `file_to_av` が記述のモードから求める権限。通常ファイルでは読取りに `read`、書込みに `write`、追記に `append` |

たとえば `O_RDWR` の通常ファイルには読取りと書込みの両方が要る。片方しか許されなければ転送を拒否する。受信者の都合で読取り専用に変えると、送信者と同じ記述を共有する `SCM_RIGHTS` の意味が変わる。

<a id="selinuxfs"></a>
### selinuxfs とポリシーの更新

[ストレージ用 Linux](../kobox2/linux-sandbox/kobox/boot/fs_mount.c) は `/sys/fs/selinux` に [Linux の selinuxfs](../kobox2/linux-sandbox/security/selinux/selinuxfs.c) をマウントする。起動時のポリシーもこのファイルシステムの `load` に渡す。ファイル名から操作を選ぶのは Linux 側で、FileD の通常の RPC と Direct Queue のどちらも登録した資格情報を使う。

| ファイル | 操作 |
|---|---|
| `enforce`、`policyvers`、`mls` | 現在の強制モード、対応するポリシー形式、MLS の状態を読む |
| `class/<種類>/index`、`class/<種類>/perms/<権限>` | ポリシー上のクラス番号と権限番号を読む |
| `context`、`access`、`create`、`relabel`、`member` | 問い合わせを書いた FD から応答を読む。別々に開いた記述の応答は互いに独立する |
| `status` | モード、更新シーケンス、ポリシーの世代を読む |
| `load` | バイナリポリシー全体を一度の write で渡す。管理端と `security:load_policy` が必要 |
| `enforce` への書き込み | 管理端と `security:setenforce` で強制モードを切り替える |

[管理操作の検査](../kobox2/linux-sandbox/kobox/boot/fs_selinux.c)は、更新要求を直列化し、書き込む利用端が持つ [FileD の管理権](filed.md#selinux-admin) と現在のポリシーの許可を確認する。permissive でもこの両方が必要になる。管理権がなければ `EPERM`、ポリシーの管理許可がなければ `EACCES` が返る。更新前には通常のファイル操作と同じくパスの可視性や DAC の検査も受ける。

Linux がポリシーの読み込みに成功すると、`status` の `policyload` が進み、アクセス判定のキャッシュが更新される。開いたままの FD でも、次の読み書きは新しいポリシーで検査される。読み込みに失敗した場合、元のポリシーと世代が有効なまま残る。利用者が `access` から得た応答は照会時点のもので、操作の許可として再利用できない。

### 実行ファイルとドメイン

[実行用の属性照会](../kobox2/linux-sandbox/kobox/boot/fs_exec.c)は書込みを止めた inode の所有者、モード、ファイル capability、マウントの `nosuid` と SELinux のラベルを一緒に扱う。主体は実行用ハンドルに対応する資格情報から取得する。Supervisor が渡すのは `no_new_privs` と次の exec に指定されたコンテキストである。

[遷移の検査](../kobox2/linux-sandbox/kobox/boot/fs_selinux.c)では、ポリシーの更新と排他して遷移先を選び、AVC で実行の許可を確認する。`no_new_privs` や `nosuid` が有効なときは、旧ドメインの権限に包含される遷移、またはポリシーが該当する `process2` の遷移を明示的に許可した場合に限る。結果はコンテキスト文字列で [Supervisor](lpr-supervisor.md#exec-credentials) に返す。

### ストレージの外にある対象

[Supervisor](lpr-supervisor.md#selinux-context) が管理するシグナル、UNIX ソケットや匿名の記述は、操作を受け取ったサーバーが主体と対象を選び、同じポリシーに照会する。通常ファイルをソケットで渡す場合は [FileD が受信者の利用端で検査する](filed.md#linux-receive)。別の Linux インスタンスとの間では数値の SID を共有しない。

[termd の PTY](termd.md#login-label) は専用の Linux で動く。slave を一つの Supervisor に結び付け、Supervisor が保持する端末ラベルと呼出スレッドのコンテキストを [FileD の照会端](filed.md#policy-query)で検査する。許可された入出力と ioctl が termd の Linux に届く。端末ラベルの変更はこの結び付きに対する操作で、コンソール用 Linux の devpts inode に書き込む処理は行わない。

## キューと共有アドレス

kobox2 transport は **Virtio 1.0 little-endian split virtqueue** を使う。各 channel は
一つの event virtqueue と一つ以上の request virtqueue を持ち、各 available / used ring
の producer は一つになる。

profile は `VIRTIO_RING_F_INDIRECT_DESC` と `VIRTIO_RING_F_EVENT_IDX`、direct / indirect
scatter-gather、任意順 completion を最初から含む。queue size、最大 chain 長、
最大 outstanding request 数は channel descriptor で固定する。正確な wire 仕様は
[kobox2 の転送仕様](../kobox2/docs/ring-transport-jp.md) を参照。

shared-memory capability には generation 内で一意な 64-bit transport-address 区間を
割り当て、descriptor の `addr` / `len` は登録区間と access right で検証する。
message envelope は protocol ID、`dev` ABI identity、opcode、flags、generation、
correlation ID、payload length を持つ。channel descriptor の schema digest が
一致しない peer とは channel を確立しない。

## 所有者の切り替え

storage_boot が起動した sandbox はマウントを維持する。各単発キューでは完了通知と解放応答を区別し、最後の解放応答を受けてから root を起動する。FileD は同じ管理端に管理用・データ用のキューを新設する。kobox2 は解除後もクライアント ID を再利用しないので、起動用の ID 1 に続いて管理用の ID 2 を登録する。

停止時には利用者の要求を止め、書き戻しとアンマウントを済ませてから装置を解放する。キューが空になった時点でも装置側の転送が終わったとは限らない。[DMA の回収条件](kernel/device.md#dma) に従う。
