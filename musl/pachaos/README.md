# PachaOS native musl

## 静的プログラムの起動

リポジトリ直下で次を実行する。Clang、LLD と[カーネル起動試験の環境](../../pacha_docs/build.md)を使う。

```sh
python3 -B musl/pachaos/smoke/boot.py
```

`.artifacts/musl-phase1/` に sysroot を含む `libc/`、試験 ELF、ビルドログを作る。
既定のシリアルログは `boot/*.log`。1・2・4 CPU で [initial.c](smoke/initial.c) を
実行し、初期スタック、TLS、errno、標準入出力、ヒープ、匿名写像、終了時のページ回収を確認する。
[protection.c](smoke/protection.c) は読み取り専用にしたページへの書き込みを試す。
この試験だけは対象アドレスでのページフォルトと終了値 -11 が成功条件になる。

任意の C ファイルを同じ libc とリンクして起動イメージに組み込む例。

```sh
out="$PWD/.artifacts/musl-phase1"
PACHAOS_MUSL_LIBC_DIR="$out/libc" PACHAOS_MUSL_APP_SOURCE="$PWD/example.c" \
  bash musl/pachaos/build/build-smokes.sh "$out/example.elf"
(cd kernel && zig build kernel -Dinitial-elf="$out/example.elf")
```

## 起動と資源の所有権

[bootstrap](../../userland/bootstrap/launch.c) が子 Task に x86-64 静的
`ET_EXEC` をロードし、64 KiB のスタックに argv、空の環境、補助ベクタを置く。
`argv[0]` は `initial`。子の終了を待ち、同じ終了値でローダーも終了する。

| 子の FD | 用途 |
|---:|---|
| 0 | 書き手のいないパイプ。読み取りは EOF |
| 1・2 | カーネルログへの書き込み |
| 3 | 自己 Task の MAP 権限。libc の写像操作用に予約 |

[syscall/core.c](syscall/core.c) が musl 内部の呼び出しを公開 ABI に変換する。
初期スレッドの FS ベースは thread.tls で設定する。TLS 初期化中にも使うため、
変換層は負のエラー番号を返し、errno の更新は musl に任せる。
mallocng は匿名 mmap と mprotect で管理領域とヒープを確保する。
共有匿名写像では作成した Memory の FD を map の成否にかかわらず閉じる。

## ファイルとスレッド

FileD がない Task でも標準入出力、ヒープ、匿名写像、時計、乱数を利用できる。
[起動時の端点委譲](../../pacha_docs/filed.md) を受けたプログラムは、FD 番号をコードに書かずにファイルを開ける。

- [files.c](syscall/files.c) は端点 FD と操作中の参照を管理する。close で新規操作を止め、最後の参照が窓と端点を解放する。
- [file_queue.c](syscall/file_queue.c) は kobox2 の専用キューを Task 内で共有する。
- [file_map.c](syscall/file_map.c) は私有写像に Snapshot と COW を使い、共有写像の同期先を保持する。MS_SYNC はファイル全体を同期し、MS_ASYNC は完了を待たない。MS_INVALIDATE は EOPNOTSUPP を返す。
- [threads.c](syscall/threads.c) は musl が用意したスタックと TLS からネイティブ Thread を開始する。pthread_create を使うサービスには起動構成で `self = ["SPAWN"]` を指定する。通常の mutex と条件変数の待機はカーネルの futex に接続する。

[ネイティブアプリの例](../../userland/storage_boot/tests/native.c) と [起動試験](../../userland/filed/README.md) を参照。静的 ELF が対象で、未対応のシステムコールには原則 ENOSYS を返す。

## 旧ランタイムの資料

以下は旧 ABI 向けの実装記録で、上記の静的ビルドには適用しない。

### ABI Boundary

musl port が直接使う kernel ABI は、process/thread、runtime、fd、mmap/munmap、futex に限定する。
daemon の IPC と capsule は `libipc` / `libcapsule` 経由で使う。
native `FUTEX_WAKE_WAIT` は wake と requeue の間へ挿入する。RDI=wake key、
RSI=wait key、R10=expected u32、R8=既存のtimeout ticks、RAX=wait status、
RDX=確定したwake数0/1（未実行・失敗はUINT64_MAX）。wait側の不一致・fault・
signalでも有効なoutbound wakeを一度試み、完了済みwakeを再送しない。
同一keyでは今回登録したcaller自身を除外する。後続番号は全shiftし、旧番号互換を
持たないため、loader／全native ELF／bootfs producerを同時に再buildする。
filesystem syscall の内部 IPC は `syscall/native.c` が raw VMO ABI を使う。
共有の `kobox2/protocol` codec と filed exec payload codec を link し、
旧 envelope / ring / 固定 payload の翻訳層は置かない。

file descriptor は実際の kernel descriptor を予約し、その番号と Linux
opaque handle の対応だけを可変長リストに保持する。予約は kernel の
FD_TABLE capacity と maximum に従って拡張する。read/stat/open cache と
独自 offset は保持せず、dup と read/write は Linux の struct file を使う。
path と I/O の上限は旧 native/filed の配列幅ではなく Linux または実際の
VMO / RAM / kernel descriptor policy に従う。

native exec は既存の spawn-and-exit 契約を維持する。argv/envp と継承
handle は共有の可変長 codec を使い、bootstrap VMO の handle 欄を filed
が patch する。成功後は親の handle だけを close し、子の duplicate を
残す。same-PID POSIX exec と MAP_SHARED の page-cache coherence は
この cutover では実装せず、後者は EOPNOTSUPP を返す。

`build/build-runtime.sh` builds the fuller PachaOS native musl runtime:

```text
.artifacts/musl-pachaos-runtime/install/usr/lib/crt1.o
.artifacts/musl-pachaos-runtime/install/usr/lib/crti.o
.artifacts/musl-pachaos-runtime/install/usr/lib/crtn.o
.artifacts/musl-pachaos-runtime/install/usr/lib/Scrt1.o
.artifacts/musl-pachaos-runtime/install/usr/lib/rcrt1.o
.artifacts/musl-pachaos-runtime/install/usr/lib/libc.a
.artifacts/musl-pachaos-runtime/install/usr/lib/libc.so
.artifacts/musl-pachaos-runtime/rootfs/usr/lib/pachaos/libc.so
.artifacts/musl-pachaos-runtime/rootfs/usr/lib/pachaos/ld-musl-x86_64.so.1
```

`build/build-app-dynamic.sh` links a PachaOS native dynamic executable against
that runtime without rebuilding libc for every server change. It uses the
installed crt objects and `libc.so`, emits PT_INTERP for
`/usr/lib/pachaos/ld-musl-x86_64.so.1`, and compiles only the app/server sources passed via
`PACHAOS_MUSL_APP_SOURCE` and `PACHAOS_MUSL_EXTRA_SOURCES`.

Deploy those runtime files only to `/usr/lib/pachaos`. The `/lib` interpreter
belongs to Linux programs run by LPR (including Alpine busybox) and must retain
the upstream Linux syscall ABI. Both native runtime files contain the same ELF;
the loader resolves its own `libc.so` dependency without searching Linux paths.
Additional native shared libraries require a native-only search policy: the
upstream loader's default non-libc search path still includes Linux `/lib` and
`/usr/lib`, and changing make's `syslibdir` does not change that search policy.

Bootstrap binaries loaded by hand-written early loaders should stay static
until that loader path explicitly supports PT_INTERP and `AT_BASE`. Services
started through filed native exec can move first.
