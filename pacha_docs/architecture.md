# PachaOS の構成

カーネルは Task と Thread の実行、メモリ、IPC、デバイスのアクセス権を管理する。ユーザー空間のサーバーは、渡された権限を使ってファイルやログインセッションを提供する。あるサービスに何ができるかを調べるときは、起動時の FD と、その後 IPC で受け取った FD を追う。

## 起動と通信

ディスクから起動する場合の構成を示す。実線は起動、点線はサービスへの要求を表す。起動するサーバーは [root のプロファイル](root-service.md) で選ぶ。

```mermaid
flowchart TD
    K[Kernel] --> B[bootstrap]
    B --> S[storage_boot]
    S --> R[root]
    R --> F[FileD]
    R --> L[logd]
    R --> D[sessiond]
    R --> C[管理クライアント]
    C -. セッション生成 .-> D
    D --> A[lpr_supervisor]
    A --> I[PID 1]
    C -. ファイル操作 .-> F
    C -. ログ .-> L
```

[storage_boot](storage-boot.md) は [kobox2](kobox2-design.md) で rootfs から root.elf を読み、装置を解放してから root に渡す。起動後のファイル操作は [FileD](filed.md) が受ける。メモリ上の起動構成では bootstrap が直接 root を起動する。構成ごとの実行手順は [ビルドガイド](build.md) にある。

## 権限を渡す

例えば root は FileD にクライアントを登録し、発行された呼出端を利用者の FD 表に配置する。以後の要求は利用者から FileD に直接届く。利用者に登録用の管理端やストレージの Device FD を渡す必要はない。

- [ネイティブ FD](kernel/fd.md) は Task 内でオブジェクト参照と権限を選ぶ番号。転送先での番号は受信側の表で決まる。
- FileD が扱うファイルのハンドルは登録したクライアントに結びつく。別 Task に利用権を渡す手順は [FileD の転送](filed.md) を参照。
- Linux の PID、親子関係、記述子の意味は [Linux 実行環境](lpr-supervisor.md) が扱う。現在のセッション起動経路は静的な native ELF を使用する。

## セッションを終了する

[sessiond](sessiond.md) はセッションごとに [Job](kernel/job.md) と [Factory](kernel/factory.md) を作る。Job の木で一緒に終了する範囲を決め、Factory の木で資源の費用を分ける。Supervisor は Workload の外にいるため、PID 1 と子 Task を停止した後も終了処理を続けられる。sessiond 自身が終了した場合は root がさらに外側の Job を回収する。

カーネルとサーバーの境界は [構造と ABI 一覧](kernel/kernel-structure.md)、サーバー同士の要求は [サービス間 IPC](userland-service-abi.md) を参照。
