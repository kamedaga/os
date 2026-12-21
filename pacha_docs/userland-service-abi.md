# サービス間 IPC

[カーネルの IPC ABI](kernel/kernel-structure.md#ipc-abi) はメッセージの配送と権限移転を扱う。本文の意味、添付 FD の本数と用途、操作の成功条件は各サービスが決める。

## 端点を配る

[root](root-service.md) は `provides` ごとに端点の対を作り、提供者に受信端を渡す。利用者の `uses` には接続先、利用者内の FD 番号、付与する権限を書く。要求と応答を一往復させる利用者には CALL、返信を求めない送信には SEND を使う。受信端を永続購読する提供者には RECV と WAIT が必要になる。

| サービス | 本文・応答の契約 | 定義 |
|---|---|---|
| [logd](logd.md) | 本文を出力し、CALL の場合は書き込み済みバイト数を返す | [受信処理](../userland/logd/native/main.c) |
| [sessiond](sessiond.md) | プロファイル名または ID を渡し、状態と操作結果を受け取る | [要求と応答](../userland/sessiond/include/session.h) |
| [FileD](filed.md) | 登録用の管理端、利用者の呼出端、ファイル単位の端点を区別する | [クライアント API](../userland/filed/include/filed/client.h) |

## メッセージと所有権

[公開定義](../abi/include/pacha/ipc.h) の `pacha_message` は本文最大 64 バイト、添付 FD 最大 4 本。受信者は許容する本文長と FD 数、期限を指定する。大きなデータには [共有メモリ](kernel/memory.md#shared-memory) を使い、その用途と書き込み可能な範囲をサービス側で決める。

1. [libipc](../userland/libipc/native/include/pacha/channel.h) の `ipc_message` で本文を作る。`ipc_attach` で指定する権限は送信元が持つ範囲に限る。転送後も送信元の FD は残る。
2. 受信には空の `ipc_inbox` を使う。本文の長さ、添付数、操作と各 FD の用途を検査してから状態を更新する。
3. 要求が返信権を持つ場合、`ipc_reply` で一度だけ返す。受信箱を解放しても保持したい FD は `ipc_detach` で取り出し、その後の close を引き受ける。
4. 受信箱は `ipc_release` で解放する。残った添付 FD と未使用の返信権を閉じる。受信箱の値コピーは参照を複製しない。

## 期限と再試行

期限は単調時計の絶対ナノ秒。0 はポーリング、`PACHA_FOREVER` は期限なし。通信エラーと返信本文中のサービスエラーは別々に扱う。配送後に期限切れになると、相手側で操作が既に完了している可能性がある。生成や書き込みを再送する前に [配送の確定点](kernel/endpoint.md) とサービス固有の規則を確認する。
