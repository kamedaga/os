# Pipe、Event、Timer — FD から読み書きする通知とデータ

[IO ABI](kernel-structure.md#io-abi) ・ [Time ABI](kernel-structure.md#time-abi) ・ [Subscription](subscription.md)

| 種類 | 生成 | 読み出す内容 | 書き込み・設定 |
|---|---|---|---|
| Pipe | `io.pipe` | バッファ内のバイト列 | 書き込み端にバイト列を渡す |
| Event | `io.event` | 蓄積した 64 ビットの値 | 64 ビットの値を加算する |
| Timer | `time.timer` | 蓄積した期限到達回数 | CONFIG で `time.arm` を呼ぶ |

## Pipe

作成時に容量を確保し、読み取り端と書き込み端を一緒に公開する。読み書きは一部だけ成功することがある。呼出側は戻り値のバイト数だけ位置を進める。読み取り側は書き手が残っていて空なら AGAIN、書き手が消えて残りを読み切れば 0 を受け取る。読み手が閉じた後の書き込みは CLOSED になる。

## Event と Timer

カウンタの読み出しに成功すると、読み出した値を消費する。たとえば [root](../root-service.md) は各サービスの準備通知に初期値 0 の Event を使う。子に WRITE を渡し、親が 8 バイトを読み、値が 1 であることを確認する。

Timer は初回期限と周期を持つ。初回期限 0 で解除し、設定を取り替えると旧設定を受け取る。設定の照会には INSPECT が必要。待ち時間中に複数回の期限を過ぎた場合、起床回数と経過した周期数は一致しない。

## 待機

読み書きが AGAIN なら、単発の `wait.once` または永続購読で対象を待つ。通知後に別の Thread が先に消費できるため、復帰後の読み書きでも AGAIN を扱う。データの消費は [io.c](../../kernel/core/io.c)、期限の管理は [timer.c](../../kernel/core/timer.c) にある。
