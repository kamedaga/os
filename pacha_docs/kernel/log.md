# PachaOS のカーネルログ

[起動バナーと短い機能名](https://l4re.org/tutorials/runimages.html)はFiasco.OC、[秒とミリ秒の表示](https://fuchsia.googlesource.com/fuchsia/+/HEAD/zircon/kernel/lib/debuglog/debuglog.rs)はZirconを参考にした。起動中はカーネルがシリアルへ直接出力する。最初のTaskは、この時点で既に終わった初期化の経過を[ログFD](log.md#log-fd)から読み取れる。

## 通常起動

QEMU TCG、4 CPU、256 MiBでの採取例。シリアルではバナーの本文だけが明るい緑になる。

```text
[00000.000] Welcome to the PachaOS Microkernel!
[00000.000] CPU0: x86-64, GDT, IDT and TSS loaded, NX and WP enabled
[00000.000] Memory map: 38 entries
[00000.000] ACPI: MADT reports 4 CPUs and 1 I/O APIC
[00000.000] Memory: 51393 free pages
[00000.000] Clock: TSC frequency from ACPI PM timer
[00000.009] PCI: 6 functions, 1 ECAM window, legacy interrupts
[00000.009] FPU: using XSAVE for user state
[00000.014] SMP: 4 CPUs online
[00000.015] Starting the initial task
seed0boot online
logd online
seed0boot services ready
seed0boot supervising logd
```

[全参加CPUの準備](../../kernel/platform/x86_64/smp.c)が整い、初期Threadを実行できる状態で `Starting the initial task` を出す。続く `seed0boot` と `logd` の行はユーザー空間が書いたもの。DMA隔離が使える構成では、PCIの行に続いて `IOMMU: DMA isolation enabled (VT-d)` または `IOMMU: DMA isolation enabled (AMD-Vi)` が入る。

## 時刻と出力先

- [時刻](../../kernel/platform/x86_64/apic.c)の起点はBSPがTSCの較正を終えた時点。較正前は `[00000.000]` と表示する。ミリ秒未満は切り捨て、秒は5桁を超えても表示する。CPUをまたぐ事象の因果関係は時刻だけで判断しない。
- [行の組立て](../../kernel/platform/log.zig)には呼出しごとに固定長のバッファを使う。`.banner` と `.boot` はBSPが初期Taskを実行する前にだけ使い、時刻と改行を含む行をリングにも残す。
- `.diagnostic` はシリアル専用。試験用の物理番地、例外レジスタ、DMA保留の原因を扱う。通常起動では正常終了したThreadの一覧やCPU別の試験結果を出さない。
- [FD 2](log.md#log-fd)にユーザーが書いたデータにはカーネルが時刻や色を加えない。見た目だけでは発生元を証明できない。

## 例外と停止

起動試験でカーネルの読取り専用ページに書き込んだときの記録。最初の行で停止した段階と原因が分かる。ページフォルトでは、`rip` が原因の命令、`cr2` がアクセス先を示す。

```text
[00000.014] PANIC stage=Online reason=page fault
[00000.014]   vector=0x000000000000000e error=0x0000000000000003
[00000.014]   rip=0xffffffff80037c64 rsp=0xffffffff80095e40
[00000.014]   cs=0x0000000000000008 rflags=0x0000000000000086
[00000.014]   cr3=0x0000000001780000
[00000.014]   cr2=0xffffffff8003c000 protection write
[00000.015] HALTED
```

[panic](../../kernel/platform/panic.zig)では最初のCPUだけが出力する。通常のログロック、ヒープ、他CPUの応答を必要とせず、UARTの送信試行には上限を設ける。時計の異常を報告している最中に再び停止処理へ入らないよう、診断時にTSCが起点を下回った場合も時刻を0にする。

[通常起動試験](../../kernel/tests/boot/native.py)と[例外・SMP試験](../../kernel/tests/boot/run.py)の実行方法は[ビルドガイド](../build.md)を参照。

<a id="log-fd"></a>
## ログFDの読書き

[初期TaskのFD 2](../../kernel/platform/x86_64/system.c) が指すログには、直近16 KiBのバイト列が残る。初期Taskが動く前の[起動ログ](log.md)と、ユーザー空間からの書込みが対象になる。リングは揮発性で、古いバイトから上書きされる。

### 読取り

`READ` 権を持つFDに対して `system.log_read` を呼ぶ。[引数とヘッダーの定義](../../abi/include/pacha/system.h) はカーネルとユーザー空間で共有する。

1. 初回は `cursor = 0` にする。`capacity` にヘッダー込みの出力バッファ長を指定する。
2. 成功時の戻り値はヘッダーと本文の合計バイト数。本文はヘッダーの直後から始まり、行の途中でも区切られる。
3. 上書きされたバイト数は `lost` で分かる。先頭位置は `cursor + lost`。続きは返された `next` から読む。読み手ごとにカーソルを保持する。
4. 末尾なら `AGAIN`、末尾を超えるカーソルなら `INVALID`。未読データがあってもヘッダーの後に1バイトも入らなければ `LIMIT` が返る。

例として、位置0から20,000バイト書いた直後に先頭から本文を128バイト読むと、`lost = 3616`、`next = 3744` になる。

### 書込みとシリアル転送

- 起動時のBSPは時刻付きの行をLFまでまとめて記録し、同じ行をUARTへ直接送る。シリアル用のバナーの色指定と、改行時に補うCRはリングに含めない。
- `WRITE` 権での `system.log_write` と `io.write` は入力したバイト列をそのまま記録する。戻り値は記録したバイト数。UARTへの送信は後でBSPが行う。
- [転送処理](../../kernel/platform/x86_64/log.c)は1回に最大64バイト分進め、未送信分は300 µs後に再試行する。32回続けて進まなければ、その時点までの未送信分を飛ばし、次の書込みで再開する。UARTの進捗は読取りの `next`・`lost` に影響しない。

[ホスト試験](../../kernel/tests/x86/log.c)で上書きとUARTの停止・再開を、[Ring 3試験](../../userland/boot_smoke/runtime.c)で起動行の分割読取りと書込み内容の一致を確認する。
