# FileD — ファイルとクライアントの管理

FileD はストレージを所有し、利用者ごとの端点からパス操作、ファイルの読み書き、写像の要求を受け付ける。[root](root-service.md) は管理端で登録を行い、利用者に専用の CALL 端を渡す。通常の操作は root を経由しない。

## 起動と接続

native libc を使う場合は [ビルダー](../userland/root/build.py) の `link(..., files=True)` でクライアントをリンクする。呼出端を FD 5 に割り当てた場合、`<pachaos/files.h>` の `pacha_files_init(5)` を呼ぶ。
openごとに専用の呼出端点と16 KiBの共有領域を受け取る。Linux側のハンドルはFileDが保持し、
closeまたは相手の切断で解放する。通常の読み書きには管理キューと別のキューを使う。

FileDの管理端は `provides` で `file_manager = true`、FD 7、RECV・WAITを指定する。
rootはこの端点を保持し、`uses` ごとにFileDへクライアント登録を依頼する。
サービスには専用端点のCALL権だけを渡す。クライアント登録と実行用openは管理端に限る。受付端の切断後も、そのクライアントの最後のファイルを閉じるまで資格情報を保持する。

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
  `file_dup` は同じ読み取り位置を持つ複製に、独立した端点と転送窓を割り当てる。
  Task 間では `file_send` で複製を送り、受信側は `file_import` 後に受信箱を解放する。
  複製は送信元の資格情報に紐づく。受信側にはファイル操作に必要な権限だけが届く。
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

## ファイル写像

[shared.c](../userland/filed/src/dispatch/shared.c) は共有写像の FD を受け取り、応答の連番、
ハンドルと権限を照合する。ページ供給は kobox2 の Pager が担当する。
[snapshot.c](../userland/filed/src/dispatch/snapshot.c) は小さな私有写像に対して変更情報を確認し、
検証できた内容を [Snapshot Cache](../userland/filed/src/snapshot_cache.c) に保持する。
キューのデータ領域より大きくファイル内に収まる私有写像は、読取り専用の
Pager 付きメモリを COW で使う。キャッシュ容量の上限はキューのデータ領域と同じ。

## 変更時に保つ条件

- 資格情報は受付端と、その端から作った全ファイルが共有する。最後の参照を失ってから失効させる。
- 購読の cookie は channel を指す。同じバッチに別の端点の通知が残り得るため、
  受付端の切断処理でファイルの channel をまとめて解放しない。
- `rt->actor` は現在処理中の要求だけに有効。単一のディスパッチャが同期的に処理する。
  非同期化する場合は要求ごとに主体を保持する必要がある。



## 停止

root が利用者を停止して管理用の呼出端を閉じると、FileD は残ったハンドルを整理し、[kobox2](kobox2-design.md) の停止を待つ。書き戻し、アンマウント、装置の解放までが所有者の責任になる。

[ビルドと試験手順](../userland/filed/README.md)
