# Pipe、Event、Timer — FD から読み書きする通知とデータ

[IO ABI](kernel-structure.md#io-abi) ・ [Time ABI](kernel-structure.md#time-abi) ・ [Subscription](subscription.md)

| 種類 | 生成 | 読み出す内容 | 書き込み・設定 |
|---|---|---|---|
| Pipe | `io.pipe` | バッファ内のバイト列 | 書き込み端にバイト列を渡す |
| Event | `io.event` | 全量または 1 を 64 ビットで返す | 64 ビットの値を加算する |
| Timer | `time.timer` | 蓄積した期限到達回数 | CONFIG で `time.arm` を呼ぶ |

## Pipe

作成時に容量を確保し、読み取り端と書き込み端を一緒に公開する。読み書きは一部だけ成功することがある。呼出側は戻り値のバイト数だけ位置を進める。読み取り側は書き手が残っていて空なら AGAIN、書き手が消えて残りを読み切れば 0 を受け取る。読み手が閉じた後の書き込みは CLOSED になる。

読み取り端の待機では `READABLE | PEER_CLOSED` を指定する。書き手が最後の書き込みを終えて閉じると、未読データがあれば両方の条件が成立する。読み切った後は `PEER_CLOSED` だけが残る。書き込み端では読み手が閉じると `WRITABLE` が解除され、`PEER_CLOSED` が成立する。いずれも最後の対端参照がなくなった時点で切断となる。

## Event と Timer

`io.event` の引数は 32 バイトの `pacha_event_create`。生成条件、初期値、消費方式、0 の予約フィールドを渡す。消費方式は生成後に固定され、複製や転送をしたすべての FD で共通になる。

| 消費方式 | 値が 3 のときの `io.read` | 読み取り後の値 |
|---|---:|---:|
| `PACHA_EVENT_DRAIN`（0） | 3 | 0 |
| `PACHA_EVENT_SEMAPHORE`（1） | 1 | 2 |

どちらも値が 0 なら AGAIN。読み取りに必要な 8 バイトを確認してから、カウンタを保護するロックの内側で消費する。`io.write` はどちらの方式でも指定値を加算する。[root](../root-service.md) の準備通知には DRAIN を使う。

Timer は初回期限と周期を持つ。初回期限 0 で解除し、設定を取り替えると旧設定を受け取る。設定の照会には INSPECT が必要。待ち時間中に複数回の期限を過ぎた場合、起床回数と経過した周期数は一致しない。

## 待機

読み書きが AGAIN なら、単発の `wait.once` または永続購読で対象を待つ。通知後に別の Thread が先に消費できるため、復帰後の読み書きでも AGAIN を扱う。データの消費は [io.c](../../kernel/core/io.c)、期限の管理は [timer.c](../../kernel/core/timer.c) にある。
