# PachaOS のカーネルログ

[起動バナーと短い機能名](https://l4re.org/tutorials/runimages.html)はFiasco.OC、[秒とミリ秒の表示](https://fuchsia.googlesource.com/fuchsia/+/HEAD/zircon/kernel/lib/debuglog/debuglog.rs)はZirconを参考にした。起動中はカーネルがシリアルへ直接出力する。最初のTaskは、この時点で既に終わった初期化の経過を[ログFD](kernel-log-ring.md)から読み取れる。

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

[全参加CPUの準備](../kernel/platform/x86_64/smp.c)が整い、初期Threadを実行できる状態で `Starting the initial task` を出す。続く `seed0boot` と `logd` の行はユーザー空間が書いたもの。DMA隔離が使える構成では、PCIの行に続いて `IOMMU: DMA isolation enabled (VT-d)` または `IOMMU: DMA isolation enabled (AMD-Vi)` が入る。

## 時刻と出力先

- [時刻](../kernel/platform/x86_64/apic.c)の起点はBSPがTSCの較正を終えた時点。較正前は `[00000.000]` と表示する。ミリ秒未満は切り捨て、秒は5桁を超えても表示する。CPUをまたぐ事象の因果関係は時刻だけで判断しない。
- [行の組立て](../kernel/platform/log.zig)には呼出しごとに固定長のバッファを使う。`.banner` と `.boot` はBSPが初期Taskを実行する前にだけ使い、時刻と改行を含む行をリングにも残す。
- `.diagnostic` はシリアル専用。試験用の物理番地、例外レジスタ、DMA保留の原因を扱う。通常起動では正常終了したThreadの一覧やCPU別の試験結果を出さない。
- [FD 2](kernel-log-ring.md)にユーザーが書いたデータにはカーネルが時刻や色を加えない。見た目だけでは発生元を証明できない。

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

[panic](../kernel/platform/panic.zig)では最初のCPUだけが出力する。通常のログロック、ヒープ、他CPUの応答を必要とせず、UARTの送信試行には上限を設ける。時計の異常を報告している最中に再び停止処理へ入らないよう、診断時にTSCが起点を下回った場合も時刻を0にする。

[通常起動試験](../kernel/tests/boot/native.py)と[例外・SMP試験](../kernel/tests/boot/run.py)の実行方法は[ビルドガイド](build.md)を参照。
