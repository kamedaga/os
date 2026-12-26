# North Linux の rootfs で PachaOS を起動する

[North Linux 0.3](https://github.com/enjolras15/north-linux/tree/4c924df21cff72926c4de09310f21f8fb88ee7e1)
のインストール用ツリーを使う。Live 用の自動ログイン設定は適用しない。
North の初回設定、systemd、LightDM、Xfce、Firefox、North Hub、Paint を保持する。

## North Linux の準備

上流の [BUILD.md](https://github.com/enjolras15/north-linux/blob/4c924df21cff72926c4de09310f21f8fb88ee7e1/BUILD.md)
に従い、専用の Ubuntu amd64 ビルダーで署名とハッシュを確認した Ubuntu Base を使う。
下のコマンドはマウント名前空間と chroot を使うため、ビルダー内で root として実行する。
最初の実行時に作業ディレクトリ `/build/north03` を上流スクリプトが作る。

```sh
export NORTH_BASE=/build/ubuntu-base-26.04.1-base-amd64.tar.gz
python3 -B pack/north/prepare.py /north /build/NorthPaintPro-0.4.0-linux-x86_64.zip /build/north03
```

`/north` は North Linux のチェックアウト。配布 ZIP 内の control、実行ファイル、
アイコン、文書と上流のデスクトップエントリ、MIME 定義から deb を作る。
上流の install.sh が参照する固定名は一時リンクで指定し、dpkg には配布版のバージョンを登録する。
上流の packages.txt の全項目と Paint を dpkg に照合する。

## 組み込みと起動確認

[PachaOS のビルド環境](../../pacha_docs/build.md) と e2fsprogs、blkid、gdisk、mtools、
Limine、OVMF、QEMU を使う。初回は以下でストレージ、ネットワーク、PTY のコアを用意する。

```sh
bash pack/scripts/build_storage_package.sh --lazy-arena --output-directory "$PWD/.artifacts/north-efi-storage"
bash pack/scripts/build_network_package.sh
bash tools/build_termd_vt.sh --pty
```

Xfce 端末には `TIOCPKT` を扱う PTY コアが必要。以前のコアがある場合も
`bash tools/build_termd_vt.sh --pty` で再生成する。

`KOBOX_STORAGE_PACKAGE`、`KOBOX_NETWORK_PACKAGE`、`KOBOX_PTY_CORE` でも既存のパッケージとコアを指定できる。
VirtIO GPU は `KOBOX_GPU_BUILD`（既定は `.artifacts/gpud-virgl`）の
`gpud-production-runtime` と `gpud-production-modules` を使う。
対応するカーネル構成で用意したビルドから `userland/gpud/build-package.sh` で作成する。
ストレージには ESP の検査・マウント制御、OFD ロック、tmpfs の POSIX ACL、VFAT と文字コード変換用の NLS モジュールが必要。
これらの変更より前に作ったパッケージは上記の手順で再生成する。
`mkfs.ext4 -d` が所有者や権限を含む全ファイルを読み取れる環境で実行する。
出力先には未作成のディレクトリを指定する。`--scratch` で一時領域を変更できる。

```sh
python3 -Bu pack/north/image.py /build/north03/root .artifacts/north-disk
```

VirtIO 入力を試す場合は上のコマンドに `--virtio-input --cpus 4` を追加する。
この構成では inputd がキーボードとマウスの PCI 機能を受け取り、North セッションに
evdev 経由でイベントを届ける。起動試験では初回設定に自動入力しない。
生成したディスクを別途ウィンドウ付きで起動するときも、同じ PCI スロットに
次の 2 デバイスを指定する。

```sh
-device virtio-keyboard-pci,disable-legacy=on,iommu_platform=on,addr=06.0 \
-device virtio-mouse-pci,disable-legacy=on,iommu_platform=on,addr=07.0
```

ウィンドウ内の位置を直接ゲストに渡すには、上のマウスの行だけを次の行に置き換える。
キーボードと PCI スロットは共通で、同じディスクで両方の構成を起動できる。
inputd はタブレットが通知する X・Y の範囲と現在値を evdev 経由で Xorg に渡す。

```sh
-device virtio-tablet-pci,disable-legacy=on,iommu_platform=on,addr=07.0
```

入力ツリーには書き込まない。`north.img` は ESP と ext4 を持つ単一の GPT ディスクで、
ext4 は既定で 16 GiB。未設定の fstab には ESP のマウント行を作る。
ルートの UUID はコメントに記録する。設定済みの fstab は変更しない。
ルートは PID 1 の起動前にマウントされるため、エラー時の読み取り専用への切り替えは
`mkfs.ext4 -e remount-ro` でファイルシステム自体に設定する。
ESP の BootFS には両パーティションの GPT 識別子と ext4 の UUID を記録する。
ストレージサービスが ext4 をマウントする。North 用 BootFS の `esp-check-partuuid` は
同じディスクの特定の ESP だけを指定する。North の systemd に
`pacha-esp-check.service` と `boot-efi.mount` を追加し、検査の後にマウントする。
検査用の `/run/pacha-esp/volume` は検査中に限り読み書きできる。
修復後の読み取り専用検査が成功してから、`/boot/efi` に VFAT でマウントする
（`umask=0077,nosuid,nodev`）。
Linux セッションにブロックデバイスを渡さない。ESP 指定のない BootFS では
これまでどおりルートだけを選択する。PachaOS はこの ext4 から
`/sbin/root.elf` を読み、FileD、termd、NetD、gpud、sessiond を経て、本来の `/sbin/init` を Linux PID 1 として起動する。

生成したディスクを QEMU へ NVMe として接続し、スナップショットモードで起動する。
起動環境は x86_64 の Q35、OVMF、Intel IOMMU、メモリ 4 GiB。
既定の 2 vCPU で起動する。4 vCPU で検証する場合は `image.py` に `--cpus 4` を指定する。
PachaOS が起動時に報告するオンライン CPU 数と指定値を照合する。
ストレージやネットワークのサンドボックス内で報告される CPU 数はこの判定に使わない。
VirtIO GPU を gpud に割り当てる。North のプロファイルとその子プロセスは primary と
render の両方を使用できる。通常の shell プロファイルには GPU を委譲しない。
VirtIO NIC は QEMU のユーザーネットワークで `restrict=on` とし、外部転送を禁止する。
COM1 に起動ログを出す。通常は PCI シリアルを端末入力に割り当てる。
`--virtio-input` のときは QEMU の `null,id=keys` に合わせて、起動プログラムが
標準入力の書き込み端を保持したまま子の終了を待つ。これで入力がない間の
2 ミリ秒ごとの UART 読み取りを省き、EOF による繰り返しの起床も防ぐ。
実際の PCI シリアルからも入力するディスクは、ビルド時に
`PACHA_BOOT_PCI_SERIAL=1` を指定する。
`north.serial.log` で ext4 と ESP のマウント、PID 1 への引き渡し、
`local-fs.target`、`boot-complete.target`、`multi-user.target`、`graphical.target`
の到達と `systemd-resolved.service`、`NetworkManager.service` の起動を確認する。
PID 1 への引き渡しから 105 秒以上、各ターゲットの到達から
5 秒以上観測する。緊急モードへの移行、systemd の凍結、初回設定サービスの失敗、
セッション異常終了はエラーとして報告し、イメージとログを残す。
初回設定が始まり、起動テストが制限時間（KVM では 360 秒、TCG では 600 秒）を迎えた場合は
QEMU の画面も `north.firstboot.png` に保存する。画面の保存は合否判定に使わない。
その他のサービスの成功、LightDM の表示、
Xfce へのログインは別途ログや画面で確認する必要がある。

## Xfce で APT を使う

`--virtio-input --cpus 4` で作ったイメージを KVM で起動する。
初回だけ `--base` を指定し、以後は同じ保存先を使う。

```sh
python3 pack/north/run.py --base .artifacts/north-disk/north.img --state .artifacts/north-desktop
python3 pack/north/run.py --state .artifacts/north-desktop
```

VirGL で起動する場合は初回も再開時も `--virgl` を付ける。
QEMU は `virtio-gpu-gl-pci` と `sdl,gl=on` を使う。
Xorg の `glamor X acceleration enabled on virgl` でサーバー側の描画を、
`glxinfo -B` でクライアント側の OpenGL レンダラーを個別に確認できる。
Xfce の端末で `LIBGL_DEBUG=verbose glxinfo -B` を実行し、`Using DRI3`、
`Accelerated: yes` と `OpenGL renderer string: virgl (...)` を確認する。
`glxgears` で歯車が回転すれば、アプリから Xorg への PRIME バッファ共有も確認できる。
North の xfwm4 は VirGL に対して `Unsupported GL renderer` と警告することがある。
この警告は xfwm4 自身の合成方式に関するもので、各アプリのレンダラーは別に確認する。

`run.py` は QEMU の IPv4 ユーザーネットワークでゲストから外部へ接続できる。
ホストの待ち受けポートは追加しない。`image.py` の自動起動試験では引き続き通信を制限する。
初回設定で決めたパスワードを `sudo` に入力する。root の直接ログインは不要。

```sh
sudo apt update
sudo apt install hello
hello
sudo apt remove hello
```

設定やパッケージの変更は保存先の `north.qcow2` に残る。元の `north.img` は
絶対パスで参照するため、移動や上書きをしない。EFI 変数は `vars.fd` に保存する。
パッケージ処理中にウィンドウを閉じない。終了前に `sync` の完了を待つ。

## 起動の到達点

North Linux 0.3 と systemd 259.9 で確認した。`PID 1 ready` は Linux の実行ファイルと
動的リンカーをロードできたことを示す。systemd は `statx` で `/proc`、`/sys`、
`/dev`、`/dev/shm`、`/dev/pts`、`/run` をマウント済みと認識する。
端末が委譲されたセッションでは `/dev/console` から初期 PTY を開く。
`TCGETS2` 対応前のコアがある場合は `bash tools/build_termd_vt.sh --pty` で再生成する。

Supervisor がセッション単位で cgroup2 の階層とプロセスの所属を管理する。
`/sys/fs/cgroup` は起動時からマウント済みで、`/proc/<PID>/cgroup` と
`cgroup.procs` は同じ所属情報を参照する。fork は親の所属を引き継ぎ、
終了したプロセスは `cgroup.events` の populated の集計から外れる。
`cgroup.events` は populated の変化を inotify の `IN_MODIFY` で通知し、
グループの削除時に監視を解除する。コントローラーの一覧は空で、資源制限は未実装。
`mount` は検査済み ESP の指定されたマウントだけを扱う。
新しいマウント名前空間の作成には対応していない。

`/proc/sys/kernel/random/boot_id` は PID 1 の起動時に生成し、セッション内で共有する。
`sethostname` は `CAP_SYS_ADMIN` を確認し、`uname` と `/proc/sys/kernel/hostname`
の値を更新する。後者は epoll で変更を監視できる。
`/proc/<PID>/oom_score_adj` の値と非特権操作の下限は fork 時に継承する。
PachaOS のメモリ不足時の終了対象選定にはこの値を使っていない。

North Linux の既定の起動先を維持した。ストレージサービスが NVMe の
ext4 と VFAT をマウントし、Linux 互換層は FileD から取得したファイルシステム種別と
デバイス番号を `/proc/self/mountinfo` に反映する。systemd が `local-fs.target` に
到達し、journald、udevd、timesyncd、D-Bus、logind が起動した。
`systemd-sysusers.service`、`systemd-udev-trigger.service`、
`systemd-journal-flush.service` の完了も確認した。NetD は VirtIO NIC を担当し、North セッションでは
`NETLINK_ROUTE`、`NETLINK_GENERIC`、UDP を扱う。デバイス通知用の
`NETLINK_KOBJECT_UEVENT` は従来どおり Supervisor が管理する。
複数スレッドが同時に poll しても、一方が取り出した通知を他方が待ち続けないように、
各スレッドの要求端に状態変化を通知する。epoll FD を共有する場合も、
待機中だけ呼び出し元のスレッドの通知端を登録する。別スレッドの `wait4` や
`vfork` が受け取る子プロセスの通知は消費しない。
再照会通知が続いても待ち時間を確認し、他のスレッドが動けるようにロックを解放する。

`systemd-resolved.service` と `NetworkManager.service` が起動し、
`multi-user.target` に到達した。初回設定が進行中の間は
`graphical.target` の到達を確認できていない。外部への通信は試験していない。
端末と PTY の両方を使えるセッションでは、`/dev/tty1` から `/dev/tty63` を
独立した PTY で必要時に開く。端末の制御、所有者とモード、inotify の監視を扱う。
仮想端末の画面切り替えと各端末へのキーボード入力の配送は未実装。

### systemd の起動確認

初回設定済みの North Linux を 4 vCPU で通常起動し、LightDM と
`graphical.target` への到達を確認した。次のコマンドは一般ユーザーで実行できる。

```sh
systemctl status --no-pager
systemctl is-system-running
systemctl --failed --no-pager
```

`systemctl status` は degraded でも終了コード 0 を返す場合がある。
検証時は `State: running`、`Failed: 0 units` で、`is-system-running` も成功した。
`Tainted: unmerged-bin:old-kernel` の表示は残る。

- ストレージサービスがマウント済みのルートを North 側で再指定しない。
  これにより生のブロックデバイスを渡さずに `systemd-remount-fs.service` が完了する。
  ESP は fstab から生成されるマウントよりも優先される `boot-efi.mount` を使う。
  `pacha-esp-check.service` が North の `fsck.fat -a` と `fsck.fat -n` を順に実行する。
  再検査に失敗した場合は検査用の書き込みを閉じ、マウントを許可しない。
- UPower と power-profiles-daemon は `PrivateUsers=yes` のまま起動する。
  互換層での `unshare(CLONE_NEWUSER)` は、管理権限のある単一スレッドの
  root で補助グループがない場合に限る。UID と GID は各 1 件の `0 0 1` に限定し、
  その名前空間内の capability は親の管理操作や FileD に渡さない。
  任意の ID 範囲、入れ子、他の名前空間の作成には対応していない。
  検証用の [private_users.c](../../userland/personality/linux/tests/integration/private_users.c)
  は使い捨ての North ゲストで root として実行する。
- `zramswap.service` は `/dev/zram0`、`e2scrub_reap.service` は
  `/dev/mapper/control` がある場合だけ起動する。いずれも現状は条件未成立で、
  zram や LVM スナップショットは提供していない。

### 初回設定中の動作

- `north-firstboot.service` は `/dev/tty7` で標準入力を準備し、
  `startx` と `xinit` から `/usr/lib/xorg/Xorg` を実行する。
  Xorg が gpud 経由で `/dev/dri/card0` を開き、Virtual-1 と画面の初期化まで進んだ。
  修正後は同じディスクの 2 vCPU と 4 vCPU の通常起動で、
  システムコールの診断出力を加えずに 1280×800 の「最初のログイン」画面が
  日本語で表示され、ユーザー north のパスワード入力待ちまで進んだ。
  入力デバイスを委譲しない構成では QEMU から Tab を送ってもフォーカスは移動しなかった。
  通常の `image.py` の起動試験はここで入力を待つ。
  診断ログでは名前空間が不足しているため
  bubblewrap が失敗し、Glycin はサンドボックスなしで動作する旨の警告を出す。
  以前の GLib の `could not allocate closure` 警告は下記の memfd 対応で解消した。

### VirtIO 入力の確認

4 vCPU の検証用 VM で QEMU の `input-send-event` からキーと相対移動、左クリックを送信した。
初回設定画面で最初の欄に文字が入り、クリックで確認欄に移り、連続入力後に
Backspace で 1 文字消えることを確認した。この試験では初回設定を確定していない。

### LightDM と Xfce の起動確認

North Linux 0.3 のディスクを複製し、QEMU/KVM、4 vCPU、4 GiB、virtio-gpu、
`snapshot=on` で起動した。試験用の inputd が evdev 経由で初回設定の入力と
LightDM へのログイン操作を行った。パスワードはゲストの起動ごとに生成する。
North の初回設定、systemd、LightDM、PAM、Xfce はそのまま使った。
試験用入力源は通常の `root.toml` に含めていない。ホストからのキーボードと
マウスの操作はこの試験の対象外。

- primary ノードを委譲されたセッションでは、logind が DRM の udev タグを
  検出し、`loginctl show-seat seat0` が `CanGraphical=yes` を返す。
  `/run/systemd/seats/seat0` にも `CAN_GRAPHICAL=1` が保存される。
- LightDM のログで north の認証成功と `/usr/sbin/lightdm-session startxfce4`
  の実行を確認した。`~/.ICEauthority` は north 所有、モード 0600 で作成された。
- `xfce4-session`、`xfwm4`、`xfsettingsd`、`xfce4-panel`、`xfdesktop` の
  稼働、X11 の `_NET_SUPPORTING_WM_CHECK` と `_NET_CURRENT_DESKTOP`、
  1280×800 の画面下部の North パネルを確認した。模擬マウスでパネルの
  North ボタンをクリックし、日本語の Whisker Menu が開くことも確認した。

### 4 CPU でのポインター操作と購読の回収

North Linux 0.3、KVM、4 vCPU、4 GiB、VirtIO Tablet の同一ディスクで、
カーネルだけを入れ替えて比較した。購読の最終参照を編集区間で返すとき、
課金元の利用権が残り、全件走査中でもなければ、その購読だけを回収する。
待機中の参照、監視の撤去、委譲元への返金はカーネルのテストで確認した。

- 初回設定画面で毎秒125回、3秒間の移動を2回送った。
  検証用カーネルで数えたシステムコール終了時の全件走査は
  414回と530回から39回と18回に減った。バックグラウンド処理の分も含む。
- 通常ビルドで初回設定、LightDM 認証、Xfce を経て下のパネルから端末を開いた。
  1440×900 の GTK ウィンドウで毎秒125回の移動を4秒間ずつ2回送り、
  タイトルバーをドラッグしてから右上の閉じるボタンで終了した。
  ホストの QEMU プロセスの CPU 使用率は 167%、175% から 147%、137% に下がった。
  100% は論理 CPU 1 個分。画面合成の設定は North の既定値を使った。
- ログイン直後に開くと、変更前後ともに `lesspipe` が子プロセスの起動や
  パイプ作成に失敗することがあった。起動処理が落ち着いてから再度開いた端末では
  このエラーは出なかった。Windows 側の実際のマウス操作による再現性は未確認。

### 試験用シリアルとストレージ要求の負荷

North Linux 0.3 の 4 vCPU、4 GiB、1440×900、VirtIO Tablet、合成ありの
Xfce で確認した。起動プログラムの null 入力処理と、ストレージ用
`sandbox.elf` にリンクする PachaOS のファイルシステムキューを変更した。
カーネルのソース、ABI、ext4 の内容、North のサービス設定は変更していない。

FileD から届く 1 ページ以下の要求は、キュー受け付けの呼び出しごとに
スタック上にコピーする。ワーカーへの引き渡しが戻った後はコピーを使わない。
大きな要求の一時マッピング、要求の長さに応じた予算管理、直接接続した
クライアントの扱いは従来どおり。境界の 4,096 と 4,097 バイトの検査は
`bash tests/run-kobox2-fs-queue-unit.sh` で実行できる。

通常起動で初回設定、LightDM 認証を経て、ログイン操作から 100 秒後に
4 秒の静止区間を置き、下のパネルから端末を開いた。タイトルバーを押したまま
4 秒間に 500 回の移動を 3 回ずつ送った。QEMU プロセスの CPU 使用率は
変更前が 153.75%、153.5%、149.75%、変更後が 132.5%、117.25%、111.25%。
100% は論理 CPU 1 個分。VirtIO GPU の flush 要求は順に 209、200、187 回と
177、202、206 回。実際の表示フレーム数とは異なる。

別の 10 秒間のドラッグで 4 vCPU の実行位置をサンプリングすると、空き領域を
探す `gap` は変更前に 9,552 件中 97 件、変更後に 9,588 件中 0 件だった。
この値は呼び出し回数を表さない。ログイン直後には資源回収と排他待ちで
4 CPU が高負荷になる区間も観測しており、起動中の負荷にはばらつきがある。

通常起動 2 回ずつで、初回設定を含む graphical.target 到達時間は変更前の
34.25、36.03 秒から 31.28、28.93 秒に、累積 CPU 時間は 86.86、89.50 秒から
79.22、68.48 秒になった。ログイン直後 30 秒の平均 CPU 使用率は変更前が
219～237%、変更後が 219～225% で、ここでの改善は明確でない。
詳細サンプリングを行わず再確認したドラッグは 114%、111%、123.75% だった。

### VirtIO 入力でのアプリ起動確認

North Linux 0.3 の 4 vCPU 構成で初回設定と LightDM 認証を経て Xfce にログインした。
検証用 VM の VirtIO キーボードとマウスに QEMU から入力を送った。

- North Hub の自動起動と Ctrl+4 による下書き画面への移動を確認した。
  libffi が memfd から固定アドレスへ配置する私有 RX マッピングは、
  別の Memory に複製した上で命令を検査する。共有 RX と RWX の memfd マッピングは拒否する。
- パネルから North Paint Pro を開いてキャンバスに線を描いた。保存と投稿は未検証。
- パネルから Xfce 端末を開き、Bash で `echo` と `pwd` の出力を確認した。
  PTY のパケットモードは kobox の Linux ドライバーに委譲する。
  通常ファイルの大きな読み取りでは転送窓をまたいで Bash の補完スクリプトを読み込める。
- PachaOS の単調時計には周波数補正が入らないため、`CLOCK_MONOTONIC_RAW` の
  時刻と分解能は単調時計と同じ値を返す。今回のログインと操作中に例外 13 は記録されなかった。

## 互換層の制約

- ネットワークが委譲されていないセッションでは `NETLINK_ROUTE` で
  リンク、アドレス、経路などを列挙すると空の一覧を返す。変更要求には
  `NLMSG_ERROR` で応答する。NetD に接続したセッションは既存の経路を使う。
- `NETLINK_KOBJECT_UEVENT` はネットワークの委譲の有無にかかわらず、
  同じセッション内のポート、グループ、送信者資格情報を扱う。
  ユーザーからカーネル通知用グループ 1 への送信は拒否する。
  ストレージで発生したデバイスイベントの転送は未実装。
  `SO_ATTACH_FILTER` は udev で確認した 32 ビット読み取り、定数との AND、
  等値分岐、定数の返却に対応し、その他の命令を拒否する。
- UNIX ソケットでは `SO_PASSRIGHTS` が無効なら FD 付きの送信を `EPERM` で拒否する。
  `SO_PASSPIDFD` は受信時に送信元の PIDFD を開く。送信元が既に回収済みなら
  `SCM_PIDFD` に負のエラー値が入る。`SO_RCVBUF` の上限は共有窓の 64 KiB。
- `personality` は x86_64 の `PER_LINUX` の照会と同一設定だけを受け付ける。
  `fchmodat2` は `AT_EMPTY_PATH` を扱えるが、名前を指定した
  `AT_SYMLINK_NOFOLLOW` は `EOPNOTSUPP` を返す。
- `CLOCK_BOOTTIME` はサスペンドのない現行環境で単調時計と同じ値を使う。
  実時間の基準は起動時に固定され、`TFD_TIMER_CANCEL_ON_SET` を発火させる時刻変更はできない。
- `F_SEAL_WRITE` は、書き込み可能な共有マッピングを一度でも許可した場合、
  他の Task での解放を確認できないため、解放後も `EBUSY` を返す。
- `/proc/self/fd/N` から通常ファイルを開き直す際はデバイス番号と inode を照合する。
  保存名が別のファイルを指す場合は `ESTALE` を返す。切り詰めを伴う再オープンには未対応。
  同じパス経由の exec では開いているハンドルを `execveat` の処理に渡す。
