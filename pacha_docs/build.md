# Build and Boot

WSL Linux 上で動作確認を行っている。

## カーネルと初期サービスの起動

リポジトリ直下から実行する。下記の試験は専用のEFIイメージを作り、rootfsを使わずに起動する。

```sh
cd kernel
zig build test core kernel
tests/x86/run.sh
tests/boot/run.py
python3 -B tests/boot/native.py
```

通常版は `kernel/zig-out/bin/kernel.elf`。[bootstrap](storage-boot.md)から
[root](root-service.md)を起動する。rootが[logd](logd.md)の準備を確認すると
`root: logd ready`、続いて `bootstrap: root ready` が出る。
この構成はメモリ上で動作する。既存rootfsのマウント、filed、LPR、デスクトップの起動は含まない。
`native.py` で通常版の1・2・4 CPUと電源断・再起動を試す。

`run.py` はRing 3試験版（`zig build kernel -Dsmoke=true`）と例外試験版を
`.artifacts/phase9/` に別途ビルドする。QEMU TCGで1・2・4 CPUの各構成を
max（256 MiB）とqemu64（512 MiB）で起動する。APIC IDが不連続な4 CPU、
NX非対応、例外試験版、RDSEEDとRDRANDを片方ずつ外した場合を含む11構成に、[デバイス管理とDMA](kernel/device.md)の25構成を加えた計36構成。
シリアル出力、CPU別レジスタ、装置のトレース、転送中の表から読み取った `*.dma.json` は同ディレクトリに残る。
Ring 3試験版は[起動ログ](kernel/log.md)に `Starting the initial task` を出した後、独立リンクした [初期プログラム](../userland/boot_smoke/main.c) をRing 3で実行する。
書込み保護試験で `User fault` が1回出る。全Taskを回収するとCPU別の記録と
`User tasks finished` を出して停止する。[SMP同期設計](kernel/smp.md)と[検証記録](../kernel/tests/README.md)を参照。

Zig 0.16.0、Python 3、nm、mtools、Limine、OVMF、QEMU x86_64 8.2.2を使用した。
装置試験にはQEMUのedu、e1000e、pci-testdev、nvme、intel-iommu、amd-iommu、userネットワークとトレース機能が必要。
NICは `restrict=on` で外部接続を制限し、割込みの発生にパケット送受信を必要としない。
必要に応じて `LIMINE_EFI` にBOOTX64.EFI、`OVMF_DIR` にOVMF_CODE_4M.fdとOVMF_VARS_4M.fdの
あるディレクトリ、`CAPOS_QEMU` にQEMU実行ファイルを指定する。

`CAPOS_QEMU_AMD_PCIE` に `amd-iommu,dma-remap=on` 対応のQEMU（11.1.2で確認）を指定すると、
AMD-ViでPCIeポート直下のNVMeも試し、合計37構成になる。通常の36構成ではAMD-ViのNVMeをルートバスに置く。
NVMeには媒体を接続せず、Identify ControllerでDMAを確認する。
VT-dの撤去済みIOVAに対する試験では `iova=0x202fc0` の変換失敗が意図的に発生する。
[判定処理](../kernel/tests/boot/devices.py)は要求元・原因・書込み範囲を照合する。

物理番地の上位ビットまで使う試験は `kernel/` で `python3 -Bu tests/boot/memory.py` を実行する。
128 MiB〜8 GiBのゲストを順番に起動し、標準6構成、`CAPOS_QEMU_AMD_PCIE` 指定時は7構成を検査する。
`python3 -Bu tests/boot/memory.py --combined` では同じ起動中に8 CPUでIPCの連続試験と装置試験を行う。
標準4構成、追加のAMD-Vi PCIeを含めると5構成になる。

[連続試験](../kernel/tests/boot/stress.py)は `kernel/` で `python3 -Bu tests/boot/stress.py --rounds 131072` を実行する。
既定は1・2・4・8 CPU。回数は各CPUのIPC往復数で、`--cpus 4 8` のように絞れる。
生成先は起動試験と同様に `CAPOS_TEST_OUT` で指定できる。

### Native musl の起動試験

リポジトリ直下で `python3 -B musl/pachaos/smoke/boot.py` を実行する。
通常版の logd に代えて、静的リンクした C プログラムを子 Task で動かす。
試験内容と任意のプログラムを組み込む手順は [native musl](../musl/pachaos/README.md) を参照。

### Native サービスの起動試験

`python3 -B userland/native/tests/boot.py` で [libpacha・libipc・libcapsule](../userland/native/README.md)
をビルドし、別Taskで動くサービスへのFD委譲とIPCを検査する。

### Linux セッションの起動試験

x86_64 用の Alpine rootfs、PCI ストレージ用の kobox2 パッケージ、`musl-gcc`、`libsepol` の開発用ヘッダーとライブラリ、`debugfs`、既存の `zydis_source` レシピの展開先を用意する。LPR 単体は `python3 -B userland/personality/linux/build_lpr.py` で `.artifacts/phase3-root/lpr.elf` に生成する。

```bash
export LPR_ALPINE=/path/to/alpine-rootfs
export KOBOX_STORAGE_PACKAGE=/path/to/pci-package
python3 -B userland/personality/linux/tests/integration/boot.py
```

一時 GPT の作成時に [SELinux の標準ポリシー](../userland/filed/policy/storage.cil) と[試験用の追加規則](../userland/personality/linux/tests/integration/labels.cil)をコンパイルする。`boot.py` は強制モードで同じ UID の異なる主体からパス、Direct Queue、FD 転送を検査する。さらに [管理操作の試験](../userland/personality/linux/tests/integration/policy_test.h) で、強制モードの切り替え、ポリシーの再読み込み、開いた FD への許可の失効を確認する。破損したポリシーを一度だけ渡すため、試験中のログには `SELinux: failed to load policy` が一度出る。`python3 -B userland/personality/linux/tests/integration/selinux.py` は permissive で同じ要求と監査記録を照合し、設定が欠けたイメージや破損したイメージでの起動拒否を確認する。

[ドメイン遷移試験](../userland/personality/linux/tests/integration/domains.c)では、同じ ELF を異なる型で配置し、既定の遷移、明示指定、`entrypoint` の拒否、`no_new_privs`、スクリプト経由の実行を比較する。さらにスレッドと親子の属性、ファイル作成時のラベル、シグナル、UNIX ソケットと `SCM_RIGHTS` の受信を検査する。成功すると `SELinux domain transitions passed` を出力する。

独自に ext4 イメージを用意する場合は、新規の作業用 rootfs にポリシーを配置してからファイルシステムを作る。次の例では `$STAGING` が作業用ディレクトリ、`$EXT4` が新規のパーティションイメージを指す。`debugfs` はマウントしていないイメージに使う。

```bash
python3 -B userland/filed/policy/install.py "$STAGING" > labels.debugfs
mkfs.ext4 -d "$STAGING" "$EXT4" 256M
debugfs -w -f labels.debugfs "$EXT4"
```

追加の CIL 規則は `install.py --rules path/to/rules.cil` で指定する。監査用のイメージを作る場合のみ `--permissive` を付ける。[起動に必要なラベル](kobox2-design.md#selinux)はホスト上のファイルに付けず、イメージの中に書き込む。

[試験](../userland/personality/linux/tests/integration/boot.py) は Alpine の BusyBox と musl 動的リンカーを一時 GPT の ext4 にコピーし、検査用の PIE と共有ライブラリを追加する。試験用ディスク内だけで `debugfs` により set-ID と `security.capability` を設定する。元の rootfs は変更しない。ストレージには `CONFIG_EXT4_FS_SECURITY=y` が必要。QEMU の 1・2・4 CPU で二つの Supervisor を同時に起動する。シェルへの入力は [管理プログラム](../userland/personality/linux/tests/integration/manager.c) が送る。両セッションで PID 1〜3 を確認し、最初のシェルが終了した後も二つ目のシェルが入力を処理できること、Direct Queue が応答したこと、終了時に全ページが戻ることを検査する。

両シェルで [semantics](../userland/personality/linux/tests/integration/semantics.c) を実行する。代替スタックとネスト、waitid と subreaper、割り込まれたパイプ読み取り、FIFO、eventfd・timerfd・signalfd、epoll、exec 後の CLOEXEC を検査する。

続く [runtime](../userland/personality/linux/tests/integration/runtime.c) は pthread、TLS、robust mutex、futex、memfd、共有写像、COW、資格情報とファイル権限を検査する。自動試験では片方だけ UID 0 で起動し、子が権限を落とした後のシグナル送信と再 open の拒否も確認する。対話用の二つのシェルはどちらも UID 1000 で、`runtime` を直接実行できる。

[credentials](../userland/personality/linux/tests/integration/credentials.c) は UID 1000 と UID 0 の両方で権限操作を行う。UID 0 の側では 65,536 件目の補助グループを使ったファイルアクセス、スレッドごとの資格情報、exec による Ambient の引き継ぎ、`CAP_SETFCAP` の有無による `security.capability` の設定可否も検査する。リーダーを UID 0 に保ち、降格したワーカーから fork した子が set-ID ELF を実行しても `no_new_privs` と UID 1234 を保つことを確認する。

[privilege](../userland/personality/linux/tests/integration/privilege.c) は UID 1000 から setuid・setgid 付き ELF と `CAP_KILL` 付き ELF を実行する。PID、補助ベクトル、FD の読取り位置、CLOEXEC、降格後の再オープン拒否と `no_new_privs` の効果を確認する。ワーカーからの fork と exec、FD 表の分離、`execveat`、スクリプト、固定配置 ELF の再実行、拡張属性の 12 操作もここで検査する。

Task 交換時の試験ではパイプやソケットにデータを残し、FD 上限を下げて set-ID 付き ELF に移る。元の番号で読み書きでき、epoll の別名と通知状態が維持されることを確認する。対話試験では [mounts](../userland/personality/linux/tests/integration/mounts.c) を set-ID 付きで配置し、`nosuid` のマウントでは実効 UID が変わらないことを検査する。同じファイルを二つのマウントから参照し、読み取り専用の側では拡張属性の取得が成功し、設定と削除が `EROFS` になることも確認する。

両シェルの終了後、[limited](../userland/personality/linux/tests/integration/profiles.toml) で UID 1201 の PID 1 を起動する。初期状態で有効なのは `CAP_SETGID` のみ。Bounding にない `CAP_KILL` を必要とする ELF の実行は `EPERM` で失敗し、元の資格情報が残る。Permitted にある `CAP_SETUID` を有効にすると UID も変更でき、通常の exec で両方の権限を失うことを確認する。

[pseudofs](../userland/personality/linux/tests/integration/pseudofs.c) は `/proc/self/exe` で自分自身を再実行し、PID 1 の資格情報、ゾンビの寿命、FD の別名、デバイス入出力、CPU 一覧、メモリと CPU 時間、FileD の /dev 項目と NVMe の PCI 属性・相対リンクを検査する。対話シェルでは次の操作で確認できる。

```sh
ps
cat /proc/1/status
cat /proc/meminfo /proc/stat /proc/uptime
ls -l /sys/bus/pci/devices
cat /sys/bus/pci/devices/*/uevent
ls /dev
cat /sys/devices/system/cpu/online
/bin/pseudofs
```

[UNIX ソケット試験](../userland/personality/linux/tests/integration/unix.c) は両方のセッションで `/bin/unix` を実行する。パス名と抽象名、半閉鎖、epoll、資格情報、異なる種類の FD の一括転送、送信者終了後の受信、MSG_PEEK、制御領域不足、循環参照の回収を検査する。対話シェルで `/bin/unix hold` を実行すると、抽象名を確保したまま Enter を待つ。A と B の両方で同時に `UNIX name reserved` と表示されることを確認できる。

[互換操作の試験](../userland/personality/linux/tests/integration/compat.c) は対話シェルから `/bin/compat` で実行できる。FD の同一性と上限、ファイル属性と変更通知、複数メッセージの送受信、System V 共有メモリ、ページの常駐と破棄、pidfd、定期タイマーを検査する。成功時には `Linux compatibility operations passed` と表示する。

<a id="linux-login"></a>
### Linux のログインを試す

下の BusyBox の対話環境に加え、x86_64 版 Ubuntu 24.04 の `login`、`su`、`sudo` と sudoers プラグイン、`id`、`getent`、glibc、Linux-PAM のモジュール、C コンパイラを使う。[イメージ作成処理](../userland/personality/linux/tests/integration/login_fixture.py)が実行ファイルと共有ライブラリをコピーし、ゲスト用にアカウントと PAM の設定を作る。ホストのパスワードやユーザー一覧は取り込まない。

```sh
python3 -B userland/personality/linux/tests/integration/console.py --login
```

`pachaos login:` に `guest`、`Password:` に `pacha` と入力する。公開された試験専用のパスワードで、root はロックされている。ホームは `/home/guest`。シェルで `id`、`getent group audio`、`tty`、`login-check` を試せる。`exit` でログアウトすると PAM セッションが閉じ、QEMU が終了する。途中で停止するには `Ctrl+]` に続いて `q` を押す。

`tester` と試験用パスワード `switch` でも直接ログインできる。`/usr/bin/id` と `capsule run /usr/bin/id` を実行すると、どちらも UID・GID 1002 になる。`guest` の場合はどちらにも補助グループ `audio` と `video` が表示される。

`guest` でログイン後は次の操作で[ユーザーの切り替えとコマンド単位の認可](sessiond.md#su-sudo)を試せる。

| 入力 | パスワード | 結果 |
|---|---|---|
| `su - tester` | `switch` | UID・GID 1002 のシェルが `/home/tester` で起動する。`exit` で guest に戻る |
| `sudo /usr/bin/id` | `pacha` | UID・GID 0 と `workload_t` を表示する |
| `sudo /bin/cat /root/probe` | `pacha` | guest が直接開けないファイルを読み、`privileged read passed` と表示する |
| `sudo /bin/sh -c id` | `pacha` | sudoers がシェルの実行を拒否する |

再起動には `--login --reuse` を使う。通常の対話用とは別のイメージを使い、変更は終了時に破棄する。[ログインの統合試験](../userland/personality/linux/tests/integration/login_test.py)は作成済みのイメージを使う。PAM の開始・終了を観測する試験や設定を変更する試験ではディスクの一時コピーを使う。`su - root` の成功を試すときだけ、そのコピー上で root のロックを解除する。

```sh
python3 -B userland/personality/linux/tests/integration/login_test.py
```

[SSH の同時ログイン試験](../userland/personality/linux/tests/integration/ssh_test.py)では、ゲスト内の Dropbear にホストの OpenSSH から接続する。試験ごとに一時鍵を生成し、QEMU の転送ポートをループバックに限定する。ホストに Dropbear がない場合は、試験用にパッケージをダウンロードして `.artifacts/ssh-server` に展開する。`owner_test.py` はネットワークを有効にしたログイン用イメージを使う。

```sh
python3 -Bu userland/personality/linux/tests/integration/ssh_test.py
python3 -Bu userland/personality/linux/tests/integration/console.py --network --login --build-only
python3 -Bu userland/personality/linux/tests/integration/owner_test.py
```

### PachaOS 上で C をコンパイルする

`--clang` はネットワーク付きのログイン環境を起動する。専用の rootfs に Alpine の Clang、musl のヘッダー、リンカー、apk を入れる。初回はホストで `unshare --user --map-root-user` が使えることと、Alpine のリポジトリへの接続が必要になる。

```sh
python3 -Bu userland/personality/linux/tests/integration/console.py --clang
```

`guest` でログインし、ホームで次を実行すると `Hello from PachaOS` と表示される。

```sh
echo '#include <stdio.h>' > hello.c
echo 'int main(void) { puts("Hello from PachaOS"); }' >> hello.c
clang hello.c -o hello
./hello
```

次回は `--clang --reuse` でビルド済みのイメージを起動できる。ゲストで作ったファイルは終了時に消える。コンパイルと終了時の資源回収をまとめて試すには、ホストで `python3 -Bu userland/personality/linux/tests/integration/clang_test.py` を実行する。

初回と再実行の時間を比較するには、イメージの作成後に次を実行する。

```sh
python3 -Bu userland/personality/linux/tests/integration/clang_test.py --benchmark
```

各起動で `clang --version` より先に `clang hello.c -o hello` を同じゲストで 2 回実行する。ホストの単調時計でコマンド送信から終了コード受信までを測る。リンクと端末の往復を含み、起動、ログイン、ソース作成、各回の生成物の実行確認は含まない。初回はゲスト内のキャッシュが対象で、ホストのディスクキャッシュは消去しない。

### CLI ツールを試す

`--cli` は Alpine の Python、NumPy、Node.js、Ruby、Perl、Git、SQLite、FFmpeg、GCC、Make、ripgrep、jq、zstd、xz などを含む専用の rootfs を使う。初回のビルド条件は `--clang` と同じ。QEMU のメモリは 2 GiB で、ゲストでの変更は終了時に消える。

```sh
python3 -Bu userland/personality/linux/tests/integration/console.py --cli
```

一般ユーザー `guest` でログインできる。次回は `--cli --reuse` で起動する。セッションを終了するには `exit` を入力する。

[CLI 統合試験](../userland/personality/linux/tests/integration/cli_test.py)は行列積、並列処理、SQLite の再オープンと整合性検査、Git のコミットと検査、動画のエンコード、ファイルロックの親子間競合などを確認する。対話環境を起動せずに試験するには、ホストで次を実行する。

```sh
python3 -Bu userland/personality/linux/tests/integration/console.py --cli --build-only
python3 -Bu userland/personality/linux/tests/integration/cli_test.py
```

### ネットワーク付きの対話環境

[netd の起動と試験](netd.md#起動と試験) に、virtio-net を使うコンソール、HTTP・SSH と Capsule の隔離試験、仮想無線機を使う WPA2 試験の手順を示す。

### BusyBox を手元の端末から操作する

上記と同じ依存物を用意し、リポジトリ直下で実行する。`KOBOX_STORAGE_PACKAGE` が未指定なら `.artifacts/ns-storage/pci-package`、次に `.artifacts/native-pkg/pci-package` を探す。`.artifacts/pine2-base-root.*` が一つだけあれば自動検出する。

[FileD のマウント名前空間](filed.md#capsule-から見えるファイル) を使うには対応する storage コアが必要になる。初回と kobox2 の storage 側を変更したときに以下を実行する。

```bash
bash pack/scripts/build_storage_package.sh --lazy-arena --output-directory "$PWD/.artifacts/ns-storage"
```

対話イメージは以下で起動する。

```bash
bash tools/build_termd_vt.sh --pty
python3 -B userland/personality/linux/tests/integration/console.py
```

Linux コアの再構築は kobox2 側を変更したときに行う。対話イメージを作成済みなら、[PTY の独立性と終了処理の試験](../userland/personality/linux/tests/integration/terminal_test.py) を `python3 -B userland/personality/linux/tests/integration/terminal_test.py` で実行できる。

シェルから `semantics` を実行すると、成功時に `Linux process and descriptor semantics passed` と表示する。`cat /hello | grep Pacha | wc -l` の結果は 1 になる。

二回目以降は `--reuse` を付けると前回のイメージをそのまま起動できる。QEMU は KVM が使える環境では KVM、ほかでは TCG を使う。ディスクはスナップショットで開くので、ゲスト内で書き換えたファイルは終了時に破棄される。

起動時間は `python3 -B userland/personality/linux/tests/integration/prompt.py --runs 5` で計測できる。作成済みの対話イメージを再利用し、QEMU 起動直前とカーネルの最初のログから、ホストに `~ $ ` が届くまでの中央値・最小値・最大値を表示する。ログは約 20 ms 間隔で転送されるため、短い区間には同時刻と記録されるものもある。

通常は Desktop シェルが一つ開く。`capsule create -c /workspace.yaml`、`capsule exec workspace /bin/sh` で作業環境に入り、`exit` で戻る。`Ctrl+]` の後に `q` で終了する。

[端末と管理端の隔離試験](../userland/personality/linux/tests/integration/isolation.c)は `capsule run -c /workspace.yaml /bin/isolation hidden` と `capsule run --filed=none /bin/isolation hidden` で実行できる。端末ラベルを変更して復元し、子だけを別のドメインに移して端末・管理端の操作を検査する。成功時は `SELinux Capsule isolation passed` と表示する。

二つの独立した端末の試験には `PACHA_DUAL_TEST=1` を指定して対話イメージを作り直す。`Two shells ready` が出ると入力先は A になる。`Ctrl+]` を押して離し、続けて `a` または `b` を押すと切り替わる。`q` を続けると両方を終了する。`exit` は選択中のシェルだけを閉じる。

A で以下を実行する。

```sh
x=alpha
stty rows 37 cols 100
stty size
```

B に切り替えて `stty size` を実行すると、初期値の `24 80` を確認できる。A に戻ると `stty size` は `37 100`、`echo "$x"` は `alpha` を返す。

[termd](termd.md) が kobox2 上の Linux PTY をシェルごとに開く。`sleep 30` の実行中に Ctrl+Z を押すと停止する。`bg`、`jobs`、`fg` の順に実行し、Ctrl+C で終了すると `echo $?` は 130 を返す。

## 構成

| Path | Role |
|---|---|
| `pacgo` | Nix devShell 内で動く Go 製 runner |
| `pack/` | pacgo 本体・CLI・pack 定義 |
| `pack/pack.yaml` | kernel / apps / rootfs / startup / disk の宣言的定義 |
| `nix/` / `flake.nix` | WSL Linux 用 toolchain 環境 |
| `.artifacts/` | 生成物・disk image・manifest・pacgo state |

## Requirements

```bash
nix develop
```

これで toolchain が全部入る。以降のコマンドはこの shell の中で叩く。

## Plan

今の workspace と app 状態を確認する。

```bash
./pacgo plan
```

## Build

カーネルと有効な userland レシピをまとめてビルドする。既存の rootfs は更新しない。

```bash
./pacgo build all
```

Alpine のミラーから lock にある APK を取得できない場合は、同じ版を保持する
ミラーを `ALPINE_MIRROR` と `PACHAOS_ALPINE_MIRROR` で指定する。固定版の
APK は lock に記録した SHA-256 で検証する。

QEMU を起動せずに rootfs、BOOTFS、Limine イメージまで更新する場合は
`./pacgo build all --image` を使う。rootfs にあるゲスト内の変更については下記「Sync」の注意を参照。

userland の生成物を更新（既存 rootfs は変更しない）:

```bash
./pacgo build userland --no-rootfs
```

rootfs の再生成も行う場合（下記「Sync」の注意を確認）:

```bash
./pacgo build userland
```

特定 app だけ:

```bash
./pacgo build userland exec --no-rootfs
./pacgo build userland fastfetch --no-rootfs
```

## Recipes and cache state

生成が必要な source は `pack/pack.yaml` の top-level `recipes` に定義する。
app は `file: {recipe: <id>, path: <output>}` で recipe の output を参照する。
同じ recipe を参照する複数 app は run、inputs、tools、outputs と cache state を共有するため、
どの app を選んだかによって rebuild 判定が変わることはない。

```yaml
recipes:
  example:
    run: ["bash", "pack/scripts/build_example.sh"]
    tools: ["bash", "clang", "ninja"]
    needs: ["generated_headers"]
    inputs:
      - {path: "userland/example", exclude: ["*.c", "*.h", "*.S"]}
      - "pack/scripts/build_example.sh"
    discover:
      - {kind: ninja, dir: ".artifacts/cmake/example"}
    outputs: [".artifacts/example/example.elf"]
apps:
  example:
    file: {recipe: example, path: ".artifacts/example/example.elf"}
```

全 recipe は flake の devShell 環境で実行する。pacgo は固定した最小環境から `nix develop`
の内外を比較し、devShell が追加・変更した変数と PATH の前置部分だけを
`.artifacts/pack/nix-env.json` に保存する。cache key は `flake.nix`、`flake.lock`、`nix/**`
と最小親環境。recipe 実行時は現在の環境へ保存した変数を重ね、保存した PATH 前置部分を
現在の PATH へ付ける。DISPLAY、PWD、TMPDIR など caller/session 固有値は cache しない。
そのため `./pacgo`（`nix develop` に入る）でも、host GPU の QEMU 用に host shell から
`PACGO_NIX_DEVELOP=1 ./pacgo` を起動しても、recipe の toolchain と判定は同じになる。
devShell が提供しない tool（`git`、`curl` など）は、その後ろの host PATH から解決される。
`tools` は recipe が実際に使う環境の PATH 上で解決された実体の内容、
`inputs` は展開された全 file の内容を追跡する。input は path 文字列のほか
`{path: ..., exclude: [...]}` を指定できる。`exclude` の basename glob と `**` path glob
に一致した file は宣言入力から除くが、この形式は `discover` がある recipe でしか使えない。
Makefile、Kbuild、Kconfig、JSON、linker script など除外対象外の file は引き続き宣言入力になる。

`discover` は build 成功後に build system が実際に読んだ dependency closure を state へ記録する。

- `kbuild`: O= directory 以下の `.*.cmd` と `include/config/auto.conf.cmd` を読み、source、header、Kconfig を記録する。relative path は各 submake の O= 側、次に srctree/VPATH 側で解決する。存在しない `$(wildcard ...)` だけを negative dependency とし、それ以外の欠落は discovery error にする。
- `kbuild-dir-file`: `dir` が指す1行の path fileを読み、その実行が選んだ digest 別 Kbuild directoryだけを `kbuild` と同様に探索する。path は `.artifacts` 内に限定する。
- `ninja`: recipe 環境の Ninja で default target の `-t inputs` と `-t deps` を取得し、source、header、CMake regeneration input を記録する。
- `depfile`: `glob` に一致する Makefile syntax の `.d` file を読む。escaped space と continuation に対応する。

recipe 自身の output と通常の `.artifacts` build tree は生成物として除外される。別 recipe の
output は実 dependency として保持され、直接の `needs` がなければ discovery は追加すべき
recipe 名を示して失敗する。workspace 外の header/toolchain file も記録し、`/nix/store`
は immutable path 自体、それ以外は内容 hash を追跡する。
`needs` にある recipe の output 配下の read は、その recipe の output digest
（下記）で追跡されるため、宣言入力に重ねて書く必要はない。

### kobox2 device package

各 device package は Linux 側と sandbox 側の 2 recipe に分かれている。

- Linux 側（`usb_hid_package`、`storage_package`、`block_packages`、`network_package`、
  `amdgpu_package`）は canonical kbuild、inventory、`build_boot_runtime.py`、
  `build_pci_package.py` を実行する。kbuild の no-op でも数十秒かかるため、userland の
  file は入力に持たない。depfile glob も `runtime/`、`provider/`、`manifest-build/`、
  `.deps/`、`*-manifest-generator.d` に限り、`sandbox.elf.d` を拾わない。
- sandbox 側（`usb_hid_sandbox`、`storage_sandbox`、`usb_storage_xhci_sandbox`、
  `nvme_sandbox`、`network_sandbox`、`amdgpu_sandbox`）は
  `pack/scripts/build_kobox2_sandbox.sh` で `build-sandbox.sh` を呼び、他 device の
  service symbol が無いことを確認する。source と header は `build-sandbox.sh` が書く
  `sandbox.elf.d` から discover する。

libpacha や adapter の変更では sandbox 側だけが再実行され、数秒で終わる。storage は
`storage_package` の `pci-package/` に sandbox を加えて bootfs 用の `package/` を作る。
AMDGPU は `amdgpu_sandbox`（`build_amdgpu_sandbox.sh`）が sandbox、`owner-policy.conf`
の digest、driver archive を作る。手動の `--cache-preflight` package は
`build_amdgpu_package.sh --cache-preflight` の後に `build_amdgpu_sandbox.sh --cache-preflight`
を実行する。

### Native ELF の build

musl libc と crt は build 設定ごとに一度だけ作る。`musl_libc`（既定）と `musl_libc_oz`
（`-Oz` と section GC 向け flag）の recipe が `musl/pachaos/build/build-libc.sh` で
`.artifacts/musl-pachaos/libc/{default,oz}` に sysroot、`libc.a`、crt object、`config`
（target と flag）、`libc.d`（読んだ musl source の depfile）を書く。約 270 の
translation unit は生成 Makefile と pacgo の jobserver で並列 compile し、内容が変わらなかった
sysroot file は以前の mtime を保つので、下流の不要な再 compile を起こさない。

native app は通常の CMake target である。各 `userland/<app>/CMakeLists.txt` は
`userland/cmake/pachaos-native.toolchain.cmake`（devShell の freestanding clang、
`x86_64-linux-musl`）を使い、`userland/cmake/pachaos_native.cmake` の
`pachaos_native_executable(<target> SOURCES ... [LIBC default|oz] ...)` で static PIE を
定義する。compile と link は上記 libc の sysroot に対して行い、host の CFLAGS/LDFLAGS や
build type 既定の flag は入らない。Ninja が translation unit 単位で差分 build するため、
共有 source の変更では各 app の該当 TU の compile と link だけが走り、libc の変更では
link だけが走る。LPR runtime（`userland/personality/linux/CMakeLists.txt`、
`build-lpr.sh` が install）も同じ toolchain と default libc の header で build する
shared object である。

共通 `pack/scripts/build_cmake_app.sh` は Ninja generator と native toolchain を固定し、
compiler、`ninja`、`ar`、`ranlib` を毎回 PATH 上の実体（recipe の tool state と同じ file）で
configure する。既存 cache が別 generator / toolchain の場合だけ `cmake --fresh` にする。
recipe の run 引数には project directory ではなく `<dir>/CMakeLists.txt` を渡す。run argv の
既存 path は暗黙の宣言入力になるため、directory を渡すと test や文書の変更でも再実行される。
compile される file は ninja discovery が記録する。

app の外にある source は独立した recipe とし、consumer は `needs` で参照する:

- `zydis_source`: `pack/scripts/download_zydis.sh` が pin した Zydis / Zycore を lock 下で
  一度だけ取得し、`.git` のない tree を `.artifacts/third_party/zydis-v4.1.1/tree` に置く。
- `live_console_assets`: libvterm の生成 table と console font を
  `.artifacts/third_party/libvterm-0.3.3/build` に組み立てる。
- `kobox2_protocol_check`: `kobox2/protocol/schema` から生成済み header が最新かを検査する。
  protocol の consumer は schema ではなく `arch`、`generated`、`include`、`src` を宣言し、
  この check を `needs` にする。
- `wsl_alpine_clang` と `copy_lpr_linux_musl`: LPR test 用の Alpine sysroot と musl runtime。
  smoke script は自分で取得せず、無ければ recipe 名を示して失敗する。

`tests/check_native_syscall_numbers.py` は native source 全体を走査するため、各 CMake build
の中ではなく `native_syscall_numbers` recipe として一度だけ実行し、CMake recipe はそれを
`needs` にする（stamp は常に同じ内容なので、再検査だけでは下流は再実行されない）。

`needs` に加え、別 recipe の output
配下を input にすると dependency edge が自動導出される。recipe state は各 `needs` の
output digest も記録する。依存 recipe が別の起動で再 build され output が変わった場合も、
consumer はその差分（`needed recipe output changed`）で再実行される。

選択した app の recipe と推移的な依存 recipe は DAG として実行される。独立した recipe
は並列実行され、全体の CPU 予算は `PACGO_BUILD_JOBS`（既定値は論理 CPU 数）で指定する。
pacgo の GNU make jobserver を子の make / Ninja / CMake build へ引き継ぐため、各スクリプト
が独自の並列数を追加する必要はない。jobserver に参加できない tool は、実行直前に利用可能な
token だけを予約し、終了時（異常終了と signal を含む）に返す。pacgo が渡すのは FIFO 形式で、
devShell の GNU make 4.4 と Ninja 1.13 はどちらもそのまま参加する。外側の make から fd 形式を
受け取った場合や古い Ninja では、`pacgo_ninja` / `pacgo_cmake_build` が token を予約して
`-j` を明示する。依存 recipe が実行されても
output 内容が同じなら、
それだけを理由に下流 recipe は再実行しない。

状態は `.artifacts/pack/build/recipes/<id>.json`、file hash の stat cache は
`.artifacts/pack/hashcache` に保存される。input/tool/run/needs output の変更、output の欠落や
外部変更に加え、discovered input の変更や negative dependency の出現があると recipe
全体を再実行する。`state status` は declared input、discovered input、negative dependency、
toolchain path のどれが変わったかを区別して表示する。

rebuild せず判定理由を確認する:

```bash
./pacgo state status
```

依存 tree を確認する:

```bash
./pacgo state graph
./pacgo state graph example
```

移行済みの既存 output が正しいと確認できている場合、その時点の状態を実行せず採用する:

```bash
./pacgo state adopt                 # output がすべて存在する recipe
./pacgo state adopt example other   # 指定 recipe（output 欠落時は error）
```

`state adopt` は「現在の output が inputs/tools に対して最新である」と利用者が明示的に
保証する操作であり、recipe 自体は実行しない。`discover` がある recipe は既存 build directory
を同じ parser で読み、その discovered/negative dependency も採用する。discover directory や
depfile がなければ、その recipe の adopt は拒否される。

recipe 宣言を実際の file access と照合する場合:

```bash
./pacgo audit deps example other
```

指定 recipe を jobserver と通常の recipe 環境のまま、Nix devShell の `strace` で一度実行する。
workspace 内の未宣言 read（directory 別、inputs 追加候補付き）、除外したのに discovery が
記録しなかった `excluded-but-read` file、読まれなかった宣言 input、
`tools` にない実行 binary、workspace 内の ENOENT（negative dependency 候補）を報告する。
未宣言 read、`excluded-but-read`、または未宣言 tool があれば non-zero。成功した trace run は通常 build と同様に
output と discovery state を記録し、失敗した run は state を記録しない。trace log は
`.artifacts/pack/logs/<recipe>.strace.log` に残る。通常 build は strace を使わない。

recipe の stdout と stderr は実行ごとに
`.artifacts/pack/logs/<recipe>.log` へ上書き保存される。失敗時は新しい recipe の開始を止め、
すでに実行中の recipe の終了を待ってから、失敗した各 log の末尾 60 行を表示する。

kernel をビルド:

```bash
./pacgo build kernel
```

通常の Limine 起動用出力: `kernel/zig-out/bin/limine/pacha-kernel.elf`

## Manifests

```bash
./pacgo gen manifests
```

| Manifest | Path |
|---|---|
| bootfs | `.artifacts/manifests/bootfs.generated.txt` |
| rootfs | `.artifacts/manifests/rootfs.generated.txt` |
| startup | `.artifacts/manifests/startup.generated.txt` |

## Sync

rootfs を再生成して反映:

注意: ext4 / XFS / Btrfs の同期は rootfs を再生成するため、manifest にないゲスト内の変更や
ファイルは保持されない。必要なデータを退避してから実行する。
`build userland`（`--no-rootfs` なし）と `qemu --prepare` にも同じ注意が必要。

```bash
./pacgo sync rootfs
```

`disk.partitions.rootfs.format` は `ext4` / `xfs` / `btrfs` を指定する。
ext4 は従来の mkfs.ext4 / debugfs 経路を使う。XFS / Btrfs は Linux の FUSE で
対象パーティションと読み取り専用の manifest ツリーを公開し、mkfs のディレクトリ
取り込み機能から直接書き込む。rootfs の追加コピーやホスト側の XFS / Btrfs マウントは行わない。
ホストには `/dev/fuse`、一般ユーザーで利用できる `fusermount3`、非特権 user namespace、
`unshare` と各 FS の作成・検査ツールが必要。sudo は使用しない。
Nix の xfsprogs には、nodev 上のデバイスノードを内容を読まずに取り込む修正を含めている。

`./pacgo fsck rootfs` は設定した種類に応じて `e2fsck -fn` / `xfs_repair -n` /
`btrfs check --readonly` を実行する。FUSE の読み取り専用パーティションを使うため、
検査用の全パーティションコピーは作らず、自動修復も行わない。

bootfs / ESP を更新:

```bash
./pacgo sync bootfs
```

ディスク root の起動先は、設定した GPT エントリーの PARTUUID から決める。
BOOTFS の `/etc/pacha/root-partuuid` は GPT 上の GUID の生バイト 16 bytes、
`/etc/pacha/root-uuid` は ext4 / XFS / Btrfs の FS UUID 16 bytes を保持する。後者は FileD の
実行ファイルキャッシュ識別用で、マウント後の FS UUID と一致しない場合は停止する。
`/etc/pacha/root-fstype` は `ext4` / `xfs` / `btrfs` のいずれかの名前を保持する。
Btrfs ではメタデータ UUID ではなく FSID を使う。3 種類を同じ storage パッケージで
提供し、指定した種類でのみマウントする。tmpfs root と一時ディレクトリの配置は共通。
許可された PCI 配下で PARTUUID が一意に一致しない場合も停止し、番号や FS UUID による
代替選択はしない。root を再フォーマットした場合は BOOTFS も更新する。

新規ディスクの disk GUID / partition GUID はランダムに生成する。既存ディスクを
開く際や rootfs の再生成時には GUID を書き換えない。この変更前の BOOTFS は
PARTUUID / FS 種別を持たないため、`storage_boot`、FileD、storage sandbox/core を
一緒に再ビルドして BOOTFS を更新する。PachaOS の syscall ABI に変更はない。

## QEMU

起動だけ:

```bash
./pacgo qemu
```

`--prepare` なしでは何もビルドしない。その代わり起動前に、既存イメージが
ソースと一致しているかをビルドせずに確認し、ずれていれば理由を警告する
（kernel の入力・stale なレシピ・manifest・rootfs・BOOTFS.IMG・Limine イメージ）。
kernel は最後の pacgo ビルドで zig キャッシュに記録された入力
（`.artifacts/pack/build/kernel-limine.json`）と比較する。
古いイメージで起動したくない場合は `--require-fresh` を付けると起動を拒否する。

build / sync も一緒にやってから起動:

```bash
./pacgo qemu --prepare
```

各段は変化がなければスキップされる。Limine イメージは入力
（KERNEL.ELF / INITAPP.ELF / BOOTFS.IMG / limine.conf / Limine 本体）と
イメージ自身のダイジェストを `limine-boot.img.inputs.json` に記録し、
すべて一致するときだけ再利用する。

再ビルドする段を絞る（rootfs / manifest / bootfs / Limine の反映は常に行う）:

```bash
./pacgo qemu --prepare --only kernel
./pacgo qemu --prepare --only userland:gpud_core,filed
./pacgo qemu --prepare --only kernel --only userland
```

`--only` で外した段が古い場合は起動前に警告する。

console を別 terminal に分ける:

```bash
./pacgo qemu --new-terminal
```

通常の Limine 起動ログ: `.artifacts/qemu-limine.log`

### Xfce / D3D12 (WSLg)

配備済みの通常 boot profile は `/sbin/pacha-boot-session` から
`startx /root/.xinitrc` → `dbus-run-session -- startxfce4` を実行する。
`/etc/pacha_boot_profile` が `console-shell` の場合は自動起動しない。

```bash
PACGO_NIX_DEVELOP=1 CAPOS_QEMU=/usr/bin/qemu-system-x86_64 \
GALLIUM_DRIVER=d3d12 GDK_BACKEND=x11 MESA_D3D12_DEFAULT_ADAPTER_NAME=Intel \
./pacgo qemu --memory 8G --cpus 4 --graphics virgl --display gtk,gl=on \
  --input-profile keyboard-tablet \
  --qemu-arg=-device --qemu-arg=ramfb --qemu-arg=-vga --qemu-arg=none
```

このコマンドは既存ディスクを再生成しない。2026-10-21 の更新後の構成では
4G で `OutOfFreePages` が発生したため、確認には 8G を使用した。
GPU acceleration の判定は Xorg log の
`glamor X acceleration enabled on virgl (D3D12 (` を確認し、
`LLVMPIPE` を成功として扱わない。

## Tests

boot smoke:

```bash
./pacgo test smoke
```

fd IPC だけを最小 init で確認:

```bash
./pacgo test fd-ipc-smoke
```

TTY interaction test:

```bash
./pacgo qemu-test
```

任意の文字列を送る場合:

```bash
./pacgo qemu-test --send "/bin/fastfetch" --expect "PachaOS"
```

## Progress

CI やログ保存したい場合は plain 表示:

```bash
PACGO_PROGRESS=plain ./pacgo sync rootfs
```

plain 表示では recipe ごとに `start <recipe> <secs>` と
`finish <recipe> <secs>` も出力する。

## Generated Files

`.artifacts/` 以下に置く。Git には含めない。

| Path | Role |
|---|---|
| `.artifacts/bin/pacgo` | compiled pacgo binary |
| `.artifacts/disk.img` | QEMU boot disk |
| `.artifacts/manifests/` | generated manifests |
| `.artifacts/userland/` | normalized userland artifacts |
| `.artifacts/pack/build/recipes/` | recipe ごとの build state |
| `.artifacts/pack/hashcache` | file content hash の persistent stat cache |
| `.artifacts/pack/logs/` | recipe ごとの stdout / stderr log |
| `.artifacts/pack/nix-env.json` | devShell 環境 cache |

### NVMeからのroot起動試験

`KOBOX_STORAGE_PACKAGE` にkobox2のPCIストレージ用パッケージのディレクトリを指定し、
`python3 -B userland/kobox2_adapter/tests/launch.py` を実行する。
QEMUの1・2・4 CPUで、試験用ext4上の `/sbin/root.elf` を起動し、FileD経由で
`/sbin/probe.elf` を読み込んでnative libcのファイル操作と終了時の回収を確認する。
packの `native_root` は `filed` を先にビルドし、
[ディスク用構成](../userland/root/profiles/storage.toml) を使う。試験用probeと自動停止は含まない。
`KOBOX_RAM_PACKAGE` だけを指定するとRAM上の空のファイルシステムを、
両方を未設定にすると不正なパッケージの拒否を試験する。

カーネル単体のビルドでは `-Dinitial-elf=<storage_bootの絶対パス> -Dinitial-storage=true`
で起動用NVMeの委譲を選択する。Limineの追加モジュールにはBootFSを一つ指定する。
`/srv/kobox2/storage/` にsandbox.elfとパッケージを置く。
`/etc/pacha/` 以下の設定は試験用の [disk.py](../userland/kobox2_adapter/tests/disk.py) で生成する。
`storage-policy` はRAMバイト数・キュー長・アリーナバイト数の順でリトルエンディアンの64ビット整数3個、
`root-uuid` はUUIDの16バイト、`root-partuuid` はGPT形式の16バイト、`root-fstype` はFS名を格納する。
