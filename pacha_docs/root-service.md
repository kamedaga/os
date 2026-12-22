# root — サービスの起動と監視

rootはサービスの起動、接続、監視、停止を担当する。新しいサービスを追加するときに
変えるのはサービス自身と起動構成。rootのCコードにはサービス名による分岐を置かない。

## セッション管理の委譲

[sessiond](sessiond.md) を起動するサービスには `sessions = {bytes = 67108864, pages = 16384}` のように全セッション分の委譲枠を指定する。自己 Task に SPAWN が必要。FD 5 と 6 は Sessions Job と Sessions Factory、FD 7 は RECV・WAIT 付きの管理端に使用する。利用者には CALL を渡す。root が追跡するのは管理サービス一つで、個々の Supervisor の起動・監視は sessiond が担当する。[構成例](../userland/sessiond/tests/sessions.toml) を参照。

## 起動構成

ホスト側でTOMLを検査し、依存順、ELFの参照、初期FDの配列を生成する。
loaderを指定しないサービスのELFはrootに埋め込む。構成の差し替えには起動イメージの再ビルドが必要になる。
名前とFD番号はこの構成と各プログラムの間の契約。

```toml
[service.logger]
image = "logd.elf"
ready_timeout_ms = 2000
restart = { attempts = 3, window_ms = 60000, delay_ms = 250 }
provides = [{ name = "write", fd = 5, rights = ["RECV"], capacity = 8 }]

[service.example]
image = "example.elf"
ready_timeout_ms = 1000
uses = [{ from = "logger.write", fd = 7, rights = ["CALL"] }]
```

- `provides` ごとにrootがEndpointの対を作る。提供者には受信端、利用者には
  指定した権限の送信端を渡す。上の例ではloggerの準備完了後にexampleが起動する。
- `uses` が依存辺を作る。通信を伴わない順序だけは `after` で表す。
  両方を含めて循環を検出する。独立なサービスは名前順で再現可能に並べる。
- ビルド時に未知のキー、重複名、存在しない依存先、循環、予約FDとの衝突、
  初期FD数の超過、端点の向きに合わない権限、埋め込み用ELFの欠落を拒否する。
  エラーには構成ファイル、対象サービス、問題のある項目を出す。
- CPUを省略した場合は親の許可集合から選ぶ。固定CPUを指定できるが、実際のCPU数と
  権限は起動時に確認する。ELFのロード失敗や権限不足は対象と操作名を添えて報告する。
- 装置照合、ファイルシステム、LinuxのPIDやプロセス管理、ログの加工、
  デスクトップの起動手順は担当サービスに置く。rootは起動後の通常のRPCに介在しない。

## 初期 Task と権限

[bootstrap と storage_boot](storage-boot.md) が root に初期 FD を設定する。メモリ起動では bootstrap から直接、ディスク起動では storage_boot を経由する。

| FD | root | root が起動するサービス |
|---:|---|---|
| 0 | EOF 用パイプ | READ |
| 1・2 | ログ出力 | WRITE |
| 3 | 自己 Task の MAP・SPAWN | MAP と、構成で許可した場合に SPAWN |
| 4 | 起動元への準備通知 | root への準備通知 |
| 5・6 | ディスク起動時の BootFS とストレージ | storage 指定時はこの二つ、sessions 指定時は委譲先の Job と Factory |
| 7・8 | Root Job と Root Factory | サービスごとの端点など。Root Job と Root Factory は配布しない |
| 9・10 | ディスク起動時の sandbox の Task と管理端 | storage 指定時に初回だけ委譲 |

標準入出力の転送には親側の TRANSFER を使う。sessiond には配下の Supervisor へ引き渡すため標準入出力の TRANSFER も付ける。ストレージ所有者には標準エラーの TRANSFER を付ける。root は提供者の起動後に受信端の元 FD を閉じ、利用者の再起動に必要な呼出端を残す。

## 監視と再起動

```mermaid
stateDiagram-v2
    [*] --> Pending
    Pending --> Starting: 依存先が全てReady
    Starting --> Ready: 準備完了
    Starting --> Stopping: 期限切れ
    Starting --> Failed: 起動失敗・早期終了
    Ready --> Failed: 予期しない終了
    Ready --> Stopping: 停止要求・依存先の喪失
    Stopping --> Pending: 依存先の再起動待ち
    Stopping --> Failed: 起動期限切れの回収完了
    Stopping --> Stopped: 計画停止
    Failed --> Pending: 再試行枠あり・遅延経過
    Failed --> Disabled: 再試行なし・上限到達
    Disabled --> [*]
    Stopped --> [*]
```

1. rootは単一のイベントループを持つ。起動ごとに値0のEventを新規作成し、
   子にはWRITEのみ、親にはREAD・WAITを残す。子が初期化を終えて要求を処理できる
   時点で64ビットの1を書き込み、FD 4を閉じる。親は読取り後にEventを閉じる。
2. `capsule_spawn` 成功でStartingへ移る。TaskのEXITEDとEventのREADABLEを
   `wait.once` で待つ。戻り値は成立数なので、起床後に対象を再検査する。
   終了を先に処理し、終了済みの子の通知で依存先を起動しない。
3. 待機期限は起動期限と再試行時刻のうち最も早い絶対時刻。
   起動は一度に1件とし、起動中も既存Taskの終了を監視する。
   Task監視数と準備用Eventの合計を `PACHA_BATCH` 以内に収める。
   構成が超える場合は生成時に診断し、監視対象を黙って落とさない。
4. 提供者が落ちたら、それに直接・間接に接続する利用者を逆依存順で停止する。
   全員の終了を確認して古い端点を閉じ、新しい端点で依存順に起動し直す。
   `after` だけの辺は連動停止に使わない。未完了の要求をrootが再送することはない。
5. 予期しない終了は終了値0も失敗とする。再試行の指定がなければ自動再起動しない。
   連動停止は利用者自身の失敗回数には含めない。上限到達時は原因と影響先をログに残す。
   無関係なサービスは動かし続ける。停止が完了しないTaskの代替は重ねて起動しない。

root自身の異常終了時に子が全て消える保証はない。bootstrapは終了を記録し、
二重起動を避けるためrootの自動再生成を行わない。

## ファイル配置

| 場所 | 責務 |
|---|---|
| `userland/bootstrap/` | 初期ELFのロード、初期FDの設定、rootの終了確認 |
| `userland/root/profiles/*.toml` | 起動するプログラム、接続、権限、再起動条件 |
| `userland/root/compile.py` | 構成検査、依存グラフとELF参照の生成 |
| `userland/root/main.c` | 初期化と FD 表の容量管理 |
| `userland/root/service.c` | 状態遷移、失敗回数、連動停止、再起動 |
| `userland/root/grants.c` | 端点とEventの作成、初期FDの構築、失敗時の回収 |
| `userland/root/session.c` | sessiond 用の親 Job と委譲枠の作成・回収 |
| `userland/root/tests/` | 別Taskで動く提供者・利用者と障害試験 |

`stop_when_ready = true` なら全サービスの準備完了後に停止する。`shutdown_ms` は準備待ちも含む起動からの期限。

## FileDとディスク上のサービス

[ディスク用構成](../userland/root/profiles/storage.toml) はFileDとlogdをrootに埋め込む。
`storage = true` は一つのサービスだけが指定でき、埋め込みELFとSPAWN権が必要になる。
FileD は初回起動時にマウント済みの sandbox を引き継ぐ。FileD が異常終了した場合、root は残った初回の sandbox の終了を確認してから再起動へ進む。再起動時は FD 5 の BootFS と FD 6 のデバイスで新しい sandbox を立ち上げる。通常停止では利用者の終了後に
要求端点の切断を検出し、ファイルを閉じ、アンマウントとデバイスの解放を待つ。

次の構成ではrootがFileDの準備を待ち、管理キューで実行用に開いたELFを読み込む。
`loader` はrootが使う端点を指定する。起動後のプログラムに渡す権限は `uses` で指定する。

```toml
[service.probe]
image = "/sbin/probe.elf"
loader = "filed.files"
uses = [{ from = "filed.files", fd = 5, rights = ["CALL"] }]
```

[Linux の起動構成](../userland/personality/linux/tests/integration/interactive.toml) では、root は sessiond に FileD の接続を二つ渡す。FD 9 は `IDENTITY` を持ち、Supervisor がスレッドの資格情報を登録して利用端を発行する。FD 12 は [SELinux の照会専用端](filed.md#policy-query)で、`file_rights = ["POLICY"]` を指定する。どちらも `rights = ["CALL", "TRANSFER"]` を使う。root は `POLICY` の接続を libc の既定の FileD 端に設定しない。

[管理プログラムから Linux を起動する構成](../userland/personality/linux/tests/integration/boot.toml) では、manager が `IDENTITY` を持つ発行端を起動時に指定する。照会専用端は root が sessiond に直接渡す。FileD の管理端は root が保持する。

[FileD の登録・ファイル操作と写像](filed.md) ・ [サービス間 IPC](userland-service-abi.md)
