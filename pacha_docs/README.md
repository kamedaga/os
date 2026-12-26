# PachaOS ドキュメント

[システム全体の構成](architecture.md) ・ [Linux の権限と Capsule（実装中）](architecture.md#linux-authority) ・ [ビルドと起動](build.md) ・ [カーネルの構造](kernel/kernel-structure.md) ・ [システムコール一覧](kernel/kernel-structure.md#abi)

## サーバーと起動

| 文書 | 調べられること |
|---|---|
| [bootstrap と storage_boot](storage-boot.md) | 起動用の権限、rootfs の読み出し、root.elf への引き渡し |
| [root](root-service.md) | 起動プロファイル、初期 FD、依存関係、監視と再起動 |
| [FileD](filed.md) | クライアント登録、ファイル操作、複製、転送、共有写像、[Linux の FD 受信](filed.md#linux-receive) |
| [kobox2](kobox2-design.md) | ストレージの所有、装置の委譲、キュー、アンマウント、[SELinux の検査](kobox2-design.md#selinux) |
| [logd](logd.md) | ログ書き込み要求、応答、出力先 |
| [netd](netd.md) | NIC の委譲、ソケット、Capsule の通信経路、[仮想 LAN と接続 Capability](netd.md#network-authority)、仮想無線の試験 |
| [termd](termd.md) | kobox2 の Linux PTY とセッションへの端点の受渡し |
| [sessiond](sessiond.md) | セッションの生成・照会・終了、予算分割、障害時の回収、[Linux のログイン](sessiond.md#linux-login) |
| [lpr_supervisor](lpr-supervisor.md) | PID 1 の起動、Workload の監視、[資格情報](lpr-supervisor.md#linux-credentials)と [exec 時の権限](lpr-supervisor.md#exec-credentials) |
| [サービス間 IPC](userland-service-abi.md) | 端点、要求と応答、添付 FD、再試行の判断 |

## カーネル

[カーネル構造と ABI](kernel/kernel-structure.md) に、[状態遷移](kernel/kernel-structure.md#states)、[ファイル構成](kernel/kernel-structure.md#files)、[Frama-C の検証対象](kernel/kernel-structure.md#proof)、[権限とエラー](kernel/kernel-structure.md#abi) をまとめている。

| 関心領域 | オブジェクトと実行機構 |
|---|---|
| 権限と予算 | [FD](kernel/fd.md) ・ [Factory](kernel/factory.md) ・ [Job](kernel/job.md) |
| 実行と同期 | [Task](kernel/task.md) ・ [Thread](kernel/thread.md) ・ [スケジューラ](kernel/kernel-structure.md#scheduling) ・ [SMP](kernel/smp.md) |
| 通信と待機 | [Endpoint と Reply](kernel/endpoint.md) ・ [Subscription](kernel/subscription.md) ・ [Pipe、Event、Timer](kernel/io.md) |
| アドレス空間 | [Memory](kernel/memory.md) ・ [Pager](kernel/pager.md) |
| ハードウェア | [Device と DMA](kernel/device.md) ・ [Log](kernel/log.md) ・ [Power](kernel/power.md) |

## 開発資料

- [カーネル開発規約](../kernel/CONTRIBUTING.md) ・ [検証手順](../kernel/tests/README.md)
- [native libc](../musl/pachaos/README.md) ・ [libpacha、libipc、libcapsule](../userland/native/README.md)
- [Mesa VirGL の資源再利用パッチ](mesa-virgl-resource-cache.md)
