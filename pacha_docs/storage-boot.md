# bootstrap と storage_boot

[bootstrap](../userland/bootstrap/launch.c) はカーネルから実行を受け取る初期 Task。メモリ起動では組み込まれた root をロードする。ディスク起動ではストレージの PCI 機能を取得し、storage_boot にその機能と BootFS の参照を渡す。PCI バス全体を操作する FD は bootstrap に残す。

## rootfs から root を起動する

1. [storage_boot](../userland/storage_boot/src/main.c) は [kobox2 の共通処理](kobox2-design.md) でボリュームを開く。ここでは root の読み出しに必要な管理キューを使う。
2. [reader.c](../userland/storage_boot/src/reader.c) が `/sbin/root.elf` を開き、転送領域に収まる単位で読み取る。短い読み取りでは実際に受け取った分だけ進む。終端より前に進捗がなくなればエラーとする。
3. ELF をメモリに保持したまま起動用のストレージを停止する。読み出しに失敗した場合も停止処理を実行する。停止を確認できなければ root を起動しない。
4. [handoff.c](../userland/storage_boot/src/handoff.c) が ELF を準備して root を生成する。ロード用バッファと引き渡した装置・モジュールの参照を解放し、準備通知と root の終了を監視する。

## 引き渡す権限

[初期 FD の定義](../musl/pachaos/include/pachaos/start.h) は起動側と受け取り側で共有する。以下はディスク起動時の **root 内の番号**。

| FD | 役割 |
|---|---|
| 0〜2 | 標準入出力。子に渡すための TRANSFER を含む |
| 3 | 自己 Task。MAP と SPAWN |
| 4 | 準備通知用 Event の書き込み端 |
| 5・6 | BootFS とストレージの Device。root が [FileD](filed.md) に渡す |
| 7・8 | Root Job と Root Factory。root が [sessiond](sessiond.md) の管理範囲を作る |

## 起動障害を調べる

`[storage_boot] loaded /sbin/root.elf` は初回の読み出しと停止に成功した時点を示す。その後の `root: filed ready` は FileD が常用のストレージを準備した時点、`[storage_boot] root ready` は root が起動構成全体の準備完了を通知した時点を示す。FileD の準備後に止まる場合は [root の依存関係と期限](root-service.md) を確認する。
