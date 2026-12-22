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
## ストレージの SELinux ポリシー（実装中）

一つのストレージ用 Linux が一つのポリシーと、コンテキストを security ID（SID）に対応付ける表を持つ。この Linux に接続する全ての FileD は同じポリシーを使う。マウント名前空間を分けると見えるパスが変わる。同じ inode を二つの Capsule に bind mount しても、ディスク上の `security.selinux` は共通である。

たとえば、同じディレクトリを A に読み書き可能、B に読み取り専用で公開できる。A からの作成にはディレクトリへの書き込みと SELinux の作成許可が要る。B では同じ UID、同じドメインでも読み取り専用マウントへの作成はできない。

### 起動とラベル

[ストレージの構成](../kobox2/linux-sandbox/kobox/manifest/profiles/storage.config)では [SELinux の依存項目](../kobox2/linux-sandbox/security/selinux/Kconfig)に合わせて `SECURITY`、`SECURITY_NETWORK`、`AUDIT`、`NET`、`INET` と `SECURITY_SELINUX` を有効にし、起動する LSM に `selinux` を含める。ext4 は `EXT4_FS_SECURITY` を使ってセキュリティ属性を扱う。

1. storage_boot は起動用の資格情報で指定された rootfs を開く。SELinux を使う構成では、その rootfs に対応するバイナリポリシーを読み込み、起動用とサービス用のコンテキストを解決してから Linux の利用端を発行する。FileD に所有者を切り替えても、マウントと読み込んだポリシーは残る。
2. 既存のラベルは VFS が取得する。新しいファイルは作成主体、親ディレクトリ、種類、名前とポリシーの規則からラベルを決める。`fscreate` の指定がある場合はそのラベルでの作成可否を検査する。ラベルのない対象はファイルシステムとポリシーの既定の扱いに従う。
3. enforcing では拒否した操作を実行しない。permissive では SELinux の拒否を監査に残し、FileD の操作権、マウント属性、Linux の所有者・モードの検査は維持する。ポリシーの読込み失敗で enforcing を解除しない。必要な初期コンテキストを解決できない環境は起動に失敗する。

ポリシーのロードと enforcing の変更はストレージ全体に作用する。管理操作には管理端と SELinux の管理権限が要る。利用端からの [selinuxfs の照会](lpr-supervisor.md#selinux-context)は発行先の主体で受ける。ポリシーを更新したときは照会結果の世代を変え、古い許可を新しい要求に使わない。

<a id="vfs-credentials"></a>
### VFS が使う資格情報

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

### ストレージの外にある対象

Linux プロセスへのシグナル、Supervisor 内の UNIX ソケット、[termd の PTY](termd.md) はこの VFS を通らない。対象を管理するサーバーが、登録した送信元と対象のコンテキスト、オブジェクトクラス、操作を使ってポリシーに照会する。呼出元が申告した SID で照会先の主体を選ばせない。別の Linux インスタンスとの間でラベルを渡すときはコンテキストを渡し、数値の SID は各インスタンスで解決する。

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
