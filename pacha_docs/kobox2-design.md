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

起動時には管理用のキューを開く。storage_boot はこの経路で root.elf を読み出す。FileD では通常の読み書きのためにデータ用のキューも開き、管理用の端点と分ける。FileD のクライアントは、登録した主体と資格情報に結びついたハンドルを使う。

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

storage_boot は実行用ハンドルを閉じ、アンマウントと DMA 解除が完了してから root を起動する。root は FileD に装置の FD を渡し、FileD が改めてマウントする。通常の起動で二回のマウントが見えるのは、この二つの所有期間があるため。

停止時には利用者の要求を止め、書き戻しとアンマウントを済ませてから装置を解放する。キューが空になった時点でも装置側の転送が終わったとは限らない。[DMA の回収条件](kernel/device.md#dma) に従う。
