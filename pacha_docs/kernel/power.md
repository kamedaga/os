# Power — 電源断と再起動

[System ABI](kernel-structure.md#system-abi) ・ [起動と停止](kernel-structure.md#states)

Power はマシン全体の電源操作を許可するオブジェクト。カーネルは [初期 Task の FD 3](../../kernel/platform/x86_64/system.c) に設定する。FD 番号は Task ごとに決まる。bootstrap が生成した通常のサービスでは FD 3 は自己 Task を指す。

| 操作 | 条件 | 結果 |
|---|---|---|
| `system.shutdown` に 0 | Power の CONTROL | 電源断 |
| `system.shutdown` に 1 | Power の CONTROL | 再起動 |

成功時には呼出元に戻らない。失敗して復帰した場合はエラーを確認する。セッションだけを終える場合は [sessiond](../sessiond.md) の STOP を使う。ファイルシステムの書き戻しと装置の停止は [FileD](../filed.md) と [kobox2](../kobox2-design.md) が担当する。
