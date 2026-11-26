# Plasma Wayland 対応

## 方針と今回の範囲

標準の Alpine Plasma Wayland セッションを PachaOS の Linux 互換レイヤーで実行する。
既存 Sway 経路は比較対象として調査するが、同じサービス構成で動くことは条件にしない。
KWin が必要とする標準サービスも含めて試し、実際に起動を止めた不足から互換レイヤーを修正する。

当初は依存パッケージの固定、独立したパッケージレイヤーの構築、
標準 `startplasma-wayland` への起動経路を用意した。現在の到達点は末尾の QEMU 検証記録に記載する。
画面表示、入力、GPU acceleration、ログアウトの実機確認は次段階であり、
ホスト上の ELF ローダー検査だけでは動作済みとしない。

## 既存 Wayland 経路の確認

| 項目 | 既存実装 | Plasma への扱い |
| --- | --- | --- |
| Sway の配布 | `tools/build_wsl_alpine_sway.sh`。Alpine v3.22 を基礎に stock Sway 1.11 / wlroots 0.19.2 等を重ねる | Sway / wlroots 自体は Plasma に含めない |
| DRM・入力 | `tests/fixtures/sway_input.sh` は `WLR_BACKENDS=drm,libinput`。`lpr_sway_launcher.c` が seatd を起動 | DRM、input の Linux 互換処理は共通の検証対象。KWin のデバイス取得方式は別途検証 |
| seat 管理 | launcher が `LIBSEAT_BACKEND=seatd`、`SEATD_SOCK=/run/seatd.sock`、`SEATD_VTBOUND=0` を設定 | KWin 6.3.6 の `Session::create()` は logind / ConsoleKit / Noop を選択し、seatd を直接使わない |
| GBM / EGL | 既存 `alpine-mesa-root`。VirGL 向け承認済み Mesa 25.1.9 ビルド | 同じ Mesa レイヤーを共有し、KWin の DRM / GBM / EGL 要求を実際に試す |
| 描画の試験条件 | Sway の C launcher は `LIBGL_ALWAYS_SOFTWARE=1` と `GALLIUM_DRIVER=llvmpipe` を設定 | この launcher は流用しない。Plasma の GPU 動作済みという根拠にも使わない |
| D-Bus | Sway launcher 自体は session bus を起動しない。通常の system bus は `seed0root/src/linux_services.h` が messagebus として起動 | Plasma は `dbus-run-session` で session bus を作る。system bus は既存サービスを使う |
| 権限 | seed0root の init 起動には filed の名前空間と TERMD / NETD / GPUD_DRM / INPUTD のクライアントを付与 | Linux の UID だけで capability は増えない。elogind のサービス起動・セッション登録・デバイス授受も検証対象 |

KWin の `session_noop.cpp` は `openRestricted()` が `-1` を返す。
logind 不在時に root なら直接デバイスを開ける、という前提は置かない。
ただし、この差分を理由に既存経路へ合わせる独自 adapter を先に作ることもしない。
標準 elogind / udev / PAM の実行に必要な Linux 互換性を実エラーに沿って調べる。
ログイン画面と認証 UI は操作成立後に追加するが、KWin が要求するセッション管理は初回起動から検証対象となる。

参照した upstream ソース:
[session.cpp](https://github.com/KDE/kwin/blob/v6.3.6/src/core/session.cpp)、
[session_logind.cpp](https://github.com/KDE/kwin/blob/v6.3.6/src/core/session_logind.cpp)、
[session_noop.cpp](https://github.com/KDE/kwin/blob/v6.3.6/src/core/session_noop.cpp)。

## パッケージと構築

`tools/manifests/alpine-plasma-v3.22-x86_64.lock` は Alpine v3.22 x86_64 の
653 APK を repository / package / version / SHA-256 で固定する。
（初期の 552 APK に polkit / polkit-common と設定・編集・計算・ヘルプ用の 23 APK を追加。）
ルートパッケージは `plasma-desktop plasma-workspace kwin konsole dolphin qt6-qtwayland
breeze breeze-icons font-dejavu dbus bash systemsettings kwrite kcalc khelpcenter`。Alpine の apk solver が選んだ依存を含める。
共通ライブラリと Python は既存 desktop / Writer の固定バージョンに合わせ、
その組み合わせを apk のオフライン依存検査で再確認する。
Plasma / KWin は 6.3.6、Qt は 6.8.3。
elogind、eudev、PAM、Xwayland などを含み、Sway 用の libudev-zero や seatd 専用 libseat に置き換えない。
依存として入る任意機能のパッケージが存在しても、その機能の動作確認済みという意味ではない。

共有 Mesa / clang / LPR musl fixture がある状態で、repo root から実行する:

```sh
python3 tools/build_alpine_plasma.py
```

出力は `.artifacts/userland-fixtures/alpine-plasma-root`。
Sway / Xfce rootfs はコピーせず、固定 APK を検証して展開する。
共通 Mesa / clang と同一のファイルは既存 `rootfs_overlay.py` で重複排除し、
異なる衝突は失敗させる。例外は既存の承認済み Mesa Gallium バイナリのみで、
既存ビルド記録と patch / binary のハッシュを確認する。新しい OSS patch は加えない。
ELF と Qt Wayland platform plugin の依存解決、fontconfig / MIME / GLib schema cache を構築時に確認する。
パッケージのインストールスクリプトや daemon はホストでは実行しない。
このレイヤーは APK の展開物であり、apk の installed database は生成しない。

pack には `alpine_plasma` app / recipe を登録している。既定では skip する。
`skip.apps` から `alpine_plasma` を外した後、構築だけを行い、
インストール済み rootfs に反映しない場合:

```sh
PACGO_NIX_DEVELOP=1 ./pacgo build userland alpine_plasma --no-rootfs
```

Plasma 用 rootfs を pack で構成する段階では、`skip.apps` から `alpine_plasma` を外し、
`alpine_xfce`、`alpine_sway`、`alpine_input` を skip する。
Plasma レイヤーには標準 libinput / eudev が含まれるため、Sway 用 input レイヤーとの混在は避ける。
`alpine_mesa`、`alpine_clang`、canonical musl / shell / 基本アカウントは既存構成を使う。
system D-Bus 設定の構築は単独の dbus APK を使い、Xfce rootfs の事前構築を要求しない。
今回の作業ではインストール済み rootfs の置換やディスクへの sync は行わない。

準備段階で確認済みの項目:

- 552 パッケージの組み合わせを native apk でオフライン検査し、依存・競合なし。
- Plasma レイヤー構築、共有ファイルの重複排除、必要ファイル検査に成功。
- 主要 ELF 11 個と Qt Wayland platform plugin 2 個のローダー検査に成功。
  結果は生成物の `/usr/share/pacha/plasma-loader-check.txt` に保存。
- system D-Bus 設定の生成元を単独 APK に変更しても、既存出力と SHA-256 が一致。
- pack の app 定義読み込み、Python / shell の構文検査に成功。

## 起動経路

guest 内の開発用エントリーは `/sbin/pacha-plasma-session`。
`userland/fixtures/linux/plasma-session.sh` を配置したもので、runtime directory と
通常の KDE session 環境を設定し、最後に次を `exec` する:

```sh
/usr/bin/dbus-run-session -- /usr/bin/startplasma-wayland
```

標準起動経路の参考: [Alpine KDE](https://wiki.alpinelinux.org/wiki/KDE)。
Plasma の component を個別に順序制御する独自 launcher は作らない。
Sway fixture の software renderer 指定やホスト由来の display 変数を引き継がない。
`init -> inittab -> pacha-boot-session -> pacha-plasma-session` の経路も用意し、
既存 `console-shell` boot profile の場合はシェルを選ぶ。
ユーザーの認証、system daemon の起動成功、logind セッションへの登録までを
この短い session script で実装済みとは扱わない。

## 次の検証

1. PachaOS 上で標準 udev / elogind の起動、system bus、セッション登録を試し、最初の失敗を保存する。
2. 標準 Plasma session を起動し、KWin / plasmashell / Konsole / Dolphin のログと process tree を取得する。
3. GPU 描画、表示、入力、ウィンドウ操作、設定保存、ログアウトを確認する。
4. 操作成立後に一般ユーザー、ログイン画面、認証、再ログイン、画面ロックを統合する。

QEMU の描画検証は AGENTS.md の D3D12 指定を使う。host renderer が
`virgl (LLVMPIPE ...)` なら GPU acceleration の合格にしない。
kernel / ABI の変更はここまでの準備には不要。必要となった場合は別途理由と影響を示し、
kernel 開発規約とサブエージェント確認の手順に従う。

## ConsoleKit2 による cgroup 非依存の起動検証

直接起動の実測では、標準 elogind は cgroup の `mount` が ENOSYS となり初期化に失敗した。
この段階で cgroup を追加するのは範囲が大きいため、KWin 6.3.6 が標準で持つ
ConsoleKit backend を試す。入れ子 compositor は使わず、KWin の DRM / input 経路を残す。

`tools/build_consolekit.sh` は ConsoleKit2 1.2.6 の無改造ソースを、固定した Alpine
ビルド依存から構築する。`--disable-libcgmanager` により session cookie 方式を使い、
libudev / libdrm / libevdev / polkit は有効にする。ビルド後に元の C/H・Autotools
定義がソース archive と一致することを検査する。出力は
`.artifacts/userland-fixtures/consolekit-root`。pack の `consolekit` app は既定では skip。

QEMU の検証用 rootfs では `alpine_plasma` と `consolekit` を有効にし、root console から
次の標準プログラムを起動する。ログイン画面の実装とは分けて検証する。

```sh
busybox mkdir -p /run/ConsoleKit /var/log/ConsoleKit
console-kit-daemon --no-daemon --debug > /run/consolekit.log 2>&1 &
ck-launch-session /sbin/pacha-plasma-session > /run/plasma-consolekit.log 2>&1 &
```

QEMU で ConsoleKit daemon の bus 名取得、cookie 発行、セッション終了時の登録解除を
確認した。次に KWin の `GetSessionByPID` が `/proc/<pid>/environ` 不在で失敗したため、
LPR と既存 LPRS に初期環境の取得を追加する。

LPRS 内部 IPC の変更理由は、別の native process で動く ConsoleKit に対し、その
Linux PID が exec 時に受け取った環境を、所有者の権限検査付きで取得させるためである。
exec 確定前の環境 VMO 登録と、PID / offset / generation を指定した取得を追加し、
既存 opcode は挿入位置から振り直す。新しい ABI バージョンや旧番号の互換処理は設けない。
LPR、LPRS、seed0root、termd を同じ定義で再ビルドする。PachaOS kernel ABI は変更しない。

初期環境の snapshot は fork で参照共有し、exec 成功で置換、失敗・終了で解放する。
長い環境を固定 RPC 欄に切り詰めず、VMO と分割読み取りで扱う。異なる exec 世代の
断片を混ぜず、別ユーザーや set-ID 対象の読み取りを root に限る権限検査を行う。
これは exec 時の初期環境であり、後から `setenv` で追加した変数の一覧ではない。

実機経路で確認した結果:

- QEMU のホスト描画は `D3D12 (Intel(R) Graphics)`。
- ConsoleKit2 の cgroup なしの構築・起動・cookie 発行・終了時の登録解除が成功。
- LPR 修正後は `/proc/self/environ` の指定変数取得、および 5000 byte の環境値を
  分割 RPC で欠損なく取得できた。
- KWin の停止位置は `Could not determine the active graphical session` から、
  ConsoleKit の具体的な Session に対する `Activate` の失敗へ進んだ。
- ConsoleKit のログは `Activation is not supported for this kind of seat`。
  現在の hvc0 セッションは VT を持たず動的 seat となるが、上流 ConsoleKit は
  static seat の VT 切替だけを実装している。`VT_GETSTATE` も現在は ENOTTY。

したがって cgroup を導入せずセッション登録と所属解決までは検証できたが、
KWin の DRM セッション確立、plasmashell の表示は未達である。
存在しない VT 番号や active 属性を捏造してこの検査を通すことはしない。
次の検討対象は既存 termd のローカル console / VT の表現と、その正規の seat 登録になる。
ConsoleKit / KWin / elogind の upstream 実装への patch は加えていない。

検証ログは `.artifacts/plasma-qemu/consolekit-final.log`、
`.artifacts/plasma-qemu/plasma-consolekit-final.log`、および同ディレクトリの
serial / console log。検証用ディスクは APK と各生成物から新規に構築し、
既存 `.artifacts/disk.img` は書き換えていない。

### VT の調査と標準実装の実行確認

既存 termd の Linux TTY island は Linux 6.8 の hvc / PTY を読み込む構成で、
VT driver は含まれていない。LPR の `/dev/console` は hvc0 に接続され、
`/dev/ttyN` の open は未実装、`/proc/<pid>/stat` の tty_nr も現在は 0 である。
したがって既存の VT 起動設定を切り替えるだけでは ConsoleKit の要求を満たさない。

ConsoleKit の `TakeControl` は、Activate の後にも KD_GRAPHICS、キーボード mode、
VT_PROCESS と解放・取得の signal handshake を使う。hvc の別名や固定 active 値だけで
Activate を通しても、画面の所有・切替・終了時の復旧は成立しない。
また、既存 storage sandbox の filesystem executor は要求を worker task 上で実行するため、
UID/GID の適用だけで VT_PROCESS の制御プロセスや制御端末を再現できるわけではない。

`kobox2/linux-sandbox/kobox/boot/vt.config` と `build_vt_test.sh` は、標準 Linux
VT / dummy console を実行する opt-in の調査用構成である。上流ソースは改造せず、
VGA / PS2 / serial controller への物理権限を仮定しない。通常の production 構成は変更しない。
この probe は kobox2 の固定された Linux 6.18.48 を使い、既存 termd の Linux 6.8
module と混在させない。TTY サービス全体の移植や新しい本番サービスの追加は行っていない。

```sh
nix develop --command bash \
  kobox2/linux-sandbox/kobox/boot/build_vt_test.sh \
  .artifacts/plasma-vt-new
```

実行結果は `VT Gate: status=0`。標準 VT の確保、切替、KD_GRAPHICS + VT_AUTO 中の
切替拒否、復帰、解放、および major 4 の実際の console driver の open を確認した。
既存 boot / SMP / memory の検査も同じ runtime で通過し、warnings は 0。
ビルド処理の既存 unit test 20 件も通過した。
ログは `.artifacts/plasma-vt/vt-gate.log` と `build-unit.log`。
再現スクリプトも新規 `.artifacts/plasma-vt-reproduce` で完走し、同じ検査を通過した。
そのログは `.artifacts/plasma-vt/reproduce.log`。

上記 gate は POSIX host 上で実行した subsystem 検証である。

### termd への接続と QEMU 検証

現在は opt-in の `termd_vt` fixture として、既存 termd が所有する非公開 worker に
標準 Linux VT / dummy console を接続した。既存 hvc / PTY island は継続して使う。
worker は物理デバイスの権限を持たず、production core に検査 gate は含めない。
`tools/build_termd_vt.sh` で pristine upstream から生成する。

LPR の `/dev/ttyN` の open / ioctl、実際の制御端末所属、foreground process group、
`/proc/<pid>/stat` の tty_nr / tpgid を termd に接続した。VT_PROCESS は Linux 内の
実際の controller task を使い、切替 signal を LPRS の Linux PID に配送する。
LPRS は認証済み呼出元の論理プロセス終了を通知する読み取り専用 channel を返す。
これは exec をまたいで存続し、真の終了時に controller と端末 mode を解放する。
root の開発セッションが対象で、一般ユーザーの login / seat 権限制御の完成は含まない。

ABI は termd の VT open / session query と LPRS の lifetime observer を追加するため
変更した。必要な位置に opcode を挿入して以後を振り直し、全 consumer を同時に再構築する。
別の ABI version や旧番号の互換経路は追加していない。

QEMU では標準 `openvt` → `ck-launch-session` → `startplasma-wayland` を実行し、
ConsoleKit の static seat0、セッションの Activate、KWin による TakeControl、実際の
VT_PROCESS 取得を通過した。終了後にセッション登録が消え、KD_TEXT に戻ることも確認した。
VT_WAITACTIVE の待機中に共有 RPC page を保持していた問題は、RPC 完了後に待機するよう
修正し、別スレッドの ioctl が進む回帰検査を追加した。

次に停止したのは ConsoleKit の `/dev/dri/card0` open。既存 gpud が DRM では意味を持たない
`O_NOCTTY` を拒否していたため、許容する open flag に追加し、QEMU で open 成功を確認した。
続いて system D-Bus の再転送で EINVAL を検出した。system bus は意図的に GPU client を
持たないが、既存の DRM export は受信済み FD にも global GPUD endpoint を要求していた。
受信済み DRM / 入力 FD は既存 transfer lease を複製して転送するよう修正した。broker に機器の open 権限を
追加せず、元の open file description の寿命を最後の受信者まで保持する。
この経路の権限不要の転送、失敗時の rollback、複数回転送後の最後の close を検査した。
QEMU の stock libdbus による DRM FD の往復、ConsoleKit の TakeDevice 成功、
KWin の Virtual-1 / CRTC 37 検出まで確認した。

その次の atomic modeset では IN_FENCE_FD に有効な sync-file FD が渡され、
scalar-only bridge が EOPNOTSUPP を返していた。FD / pointer の値に未対応のまま
IN_FENCE_FD / OUT_FENCE_PTR / WRITEBACK_OUT_FENCE_PTR を公開していた能力通知を修正し、
標準 Linux から取得したプロパティ名で対象を除外する。count / fill / 小さい出力バッファで
同じ一覧になるよう、内部で全一覧を取得してから絞る。未対応の sync-file bridge を
新設せず、既存の implicit synchronization を選べるようにする。
count / fill / truncation、live property ID、割当・取得エラーの回帰検査を追加した。
この修正後、QEMU で Plasma の壁紙とパネルの表示に到達した。
KWin の supportInformation は Compositing is active、OpenGL / EGL、
`virgl (D3D12 (NVIDIA GeForce RTX 3050))`、Mesa 25.1.9 を返した。
画面記録は `.artifacts/plasma-qemu/plasma-nvidia.png`、取得結果は
`.artifacts/plasma-vt/kwin-support-nvidia.txt`。QEMU の screendump は GL scanout に
対し no surface を返すため、実際の GTK window を XGetImage で取得した。

Intel の D3D12 経路ではホスト Mesa 25.2.8 が device loss 後に SIGSEGV を起こした。
ホスト stack を採取し、利用可能な NVIDIA に切り替えて D3D12 GPU acceleration を維持した。
llvmpipe やソフトウェア描画は合格条件にしていない。ホスト OSS の patch も加えていない。

入力は相対マウスで迂回しない。QEMU query-mice は QEMU Virtio Tablet を current=true /
absolute=true と返し、ゲストの EVIOCGABS も X / Y とも 0..32767 を返す。
ただし標準 udev が旧 inputd の syspath を認識しなかったため、input class と canonical な
/sys/devices graph への相対リンクを修正した。ConsoleKit は polkit 不在時の照会で終了したため、
既存サービスが使う polkit / polkit-common を同じ Alpine pin から追加した。
標準 udevadm で event1 の syspath、ID_INPUT_MOUSE=1、SUBSYSTEM=input の取得に成功した。
その後に入力 FD の D-Bus 再転送も既存 lease を保持する経路へ修正した。
修正後は ConsoleKit が event0 / event1 を取得し、KWin に渡せることを確認した。
絶対座標の注入に対し、実際の event1 から EV_ABS X=12345 / Y=23456 と SYN_REPORT を取得した。
手動操作を含め、Plasma 上で Dolphin と Konsole の表示、マウス操作、Konsole へのキー入力を確認した。
相対 PS/2 マウスは query-mice の current=false、Virtio Tablet は current=true / absolute=true のまま。

検証 VM の /etc/localtime を Asia/Tokyo に設定し、date が JST +0900 を返すことを確認した。
時計 applet も標準 PlasmaShell scripting API で Asia/Tokyo に設定し、パネルに JST の時刻が表示された。
Konsole は起動中の Plasma の環境を継承して起動し、別のセッション bus は作っていない。
この時点の画像は `.artifacts/plasma-qemu/plasma-konsole-tokyo.png`。

未検証・残件は、一般ユーザーのログイン、ログアウト / VT 切替を含む一連の終了操作。
終了処理では EVIOCREVOKE の scalar 引数を LPR が pointer と扱う警告も観測している。
一部 applet の追加 QML module、UDisks / UPower 等の周辺サービスは未構成であり、
デスクトップ全機能の完成とはしない。これらを起動前に独自サービスで補う実装は加えていない。

検査は VT backend、WAITACTIVE の並行 ioctl、プロセス終了 / exec、proc snapshot、
TTY fork / signal、DRM open flag の unit と、実 Linux controller の host gate を使用した。
QEMU の検証用ディスクのみ更新し、既存 rootfs、upstream OSS、CapabilityOS kernel は変更していない。

## 標準アプリ追加とメニュー起動の検証

System Settings 6.3.6、KWrite / KCalc / KHelpCenter 25.04.2 と依存を固定して追加した。
追加 APK は署名を検査し、既存 pin を含む組み合わせも apk のオフライン solver で確認した。
Discover は Alpine の libapk-qt が要求する libapk.so.2.14.9 と現行提供の
libapk.so.2.14.10 が一致せず、通常の apk solver で解決できなかったため含めていない。
ABI を偽装するリンクや upstream patch は作っていない。

パッケージ抽出では APK の post-install script を実行しないため、標準コマンドへの
BusyBox リンクが欠けていた。実際に pipewire-launcher が pgrep 不在でループした。
既存 XFCE fixture と同じ方法で grep / sed / hostname と、今回要求された
pgrep / pkill のリンクを構築時に用意した。GNU coreutils が所有するコマンドは追加対象外。
起動中のゲストで標準リンクを補完し、kbuildsycoca6 --noincremental 実行後に
Kickoff の Konsole / System Settings 検索項目が表示されることを確認した。
直接起動した Konsole と System Settings のウィンドウ表示も確認した。
Konsole のメニュー起動で停止した原因は procfs の comm の長さだった。
LPRS の内部名 startplasma-wayland をそのまま /proc/PID/stat に出力していたが、
Linux の TASK_COMM_LEN は NUL 込み 16 バイトである。
Konsole 25.04.2 の ProcessInfo.cpp はこの上限を使って閉じ括弧を探すため、
19 バイトの名前では検索位置が -1 になり、同じフィールドの解析を繰り返した。
直接起動は親プロセスの名前が短いため再現しなかった。
LPR の stat / status / comm 出力だけを 15 バイトに制限し、内部名・cmdline は保持した。
回帰テストは実際の startplasma-wayland と Konsole の解析範囲を使用し、
status / comm の一貫性と cmdline の非切り詰めも検証する。
カーネル、IPC ABI、KDE / musl の変更は不要だった。
一時的なシステムコール診断は除去した。
修正イメージの再起動後、実メニューから起動した Konsole（PID 203 / PPID 78 plasmashell）
のウィンドウ表示と、利用者による ls / uname -a の実行を確認した。
.desktop の起動オプション変更や TZ のアプリ単位の上書きは使っていない。
画面記録は `.artifacts/plasma-qemu/final-konsole-menu.png`。
KWin は再起動後も `virgl (D3D12 (NVIDIA GeForce RTX 3050))` / EGL / compositing active。
追加アプリの実行ファイル、JST +0900、標準 pgrep リンクも再起動後に確認した。

Asia/Tokyo の zoneinfo と /etc/timezone を fixture に設定し、再構築後も保持する。

## 追加アプリの固定構成

利用者の依頼により、画面・音量・ネットワーク・電源・Bluetooth の設定、
システム監視・情報表示、Ark、Spectacle、Gwenview、Okular、KDE polkit agent、
IBus Anthy、日本語 Noto CJK フォントと Firefox を追加した。
Firefox は以前のゲスト内 apk add と同じ Alpine v3.22 の Firefox 142.0-r0 を使い、
移植済み LPR 上で起動する。Firefox 本体のソース変更や独自ビルドは加えていない。
一時的なゲスト内インストールではなく、固定 lock と fixture builder に含める。

KDE agent のパッケージ依存に合わせ、polkit の provider を polkit-elogind に統一した。
ライブラリを二重配置しない。既存の ConsoleKit 起動経路は維持する。
音量パネルが要求する pulseaudio provider は既存 PipeWire に合う pipewire-pulse を使う。
英語用 ICU data と full data の重複も除去し、日本語を含む full data に統一した。
653 APK 全体を版指定した apk のオフライン solver で検査し、依存・競合なし。
新規取得 APK の署名検査と、追加アプリ / KCM / Firefox libxul のローダー検査に成功した。
ログは `.artifacts/plasma-apps-full/{verify,dependencies,build}.log`。

## Firefox 併用時のパネル終了の調査

追加アプリ構成で Firefox を起動すると、plasmashell が
`The Wayland connection experienced a fatal error: Not supported` で終了した。
失敗時だけの Unix FD 診断を追加したところ、PID 88 (plasmashell) が
provider 7 (既存の PIPE backend) の FD 64 を送る際に EOPNOTSUPP を返していた。
通常のパイプの SCM_RIGHTS export/import が不足していたため、LPR の
既存 FD transfer 経路に native pipe endpoint の複製・検証・import を追加した。
Unixd の既存 escrow が保持する能力を使い、新しいサービスやカーネル変更、
プロトコル番号・ABI バージョンの追加は行わない。

`tests/lpr_linux_pipe_rights.py` は QEMU の LPR 上で PASS。
読み書き両端の転送、受信 FD の再転送、送信元を閉じた後の読み書き、
最後の書き込み端の close 後の EOF、NONBLOCK、MSG_CMSG_CLOEXEC を確認した。

別途、通常の write のフレームに eventfd overflow 用の約 34 KiB の局所領域が
常時確保され、16 KiB の非同期障害報告スタックを超えていた。
既存 eventfd 処理を noinline helper に分け、通常 write の保守的な静的スタック量は
56 bytes に減った。`tests/check_lpr_write_stack.py` で生成済み LPR を検査する。
Unix rights、DRM/input FD forwarding、entry stack の既存テストも PASS。

パイプ対応後は Firefox のローカル HTML、日本語テキストと JavaScript の実行結果を
パネルと同時に表示できた (`.artifacts/plasma-qemu/pipe-fix-firefox.png`)。
Konsole も同時起動し、plasmashell PID 94 が生存していることを確認した。
この時点の Firefox は stock の X11 fallback を使用していた。
追加の失敗診断では Firefox の sendmsg flags=0x40000040 が拒否されていた。
Linux ホストで MSG_CMSG_CLOEXEC | MSG_DONTWAIT の sendmsg が成功することを実測し、
LPR も送信時の MSG_CMSG_CLOEXEC を無視して受け付けるよう修正した。
Firefox のセキュリティ警告や sandbox 設定は変更していない。

最終再起動でも送信時 MSG_CMSG_CLOEXEC を含むパイプ回帰テストが PASS。
Firefox の Wayland 拒否・X11 fallback ログは消え、日本語 HTML と JavaScript を表示した。
Firefox、Konsole、画面設定アプリを並行起動後も plasmashell PID 89 は生存し、
DBus の読み取りで panelCount=1、パネルの描画とアイコンクリックによる Firefox の
切り替えを確認した。証跡は `.artifacts/plasma-qemu/final-firefox-panel.png`。
最終ログに Unix FD transfer の失敗診断、PAGEFAULT、lpr-fault の再発はない。
KWin は virgl (D3D12 (NVIDIA GeForce RTX 3050)) / EGL で compositing active、
QMP では QEMU Virtio Tablet が current=true / absolute=true。

ただし Firefox には OS sandbox 機能に関する標準警告が表示される。
電源・認証の privileged helper、音声サーバー接続、日本語入力の実動作は未解決または未検証。
追加パッケージの配置成功と、それらの機能の成立は区別する。

## poll の種類判定の重複削減

性能調査で ppoll → poll_scan から種類ごとの FD-table lock/pin が繰り返されていたため、
一度の pin で ops_id / EVENT subtype を分類するよう変更した。
パイプは分類時の pin をバッチ完了まで保持し、他 provider の poll 検証は維持する。
カーネル・ABI・標準アプリには変更を加えない。
ASAN/UBSAN の dispatch / batch prefix、pipe poll、epoll IO race のテストに成功。
QEMU 上でも pipe / Unix socket / eventfd の poll readiness・HUP・無効FD を確認した。
同じ4 vCPU・8 GiB・D3D12構成でウォーム時のKonsole→シェル実行は、
3回の中央値3.155秒→2.382秒（観測上24.5%短縮）。
待機中のCPUは約408%のままで、高頻度wakeと共有ロックの負荷は残る。
詳細・比較の制約と生データは `.artifacts/plasma-perf/report.md` と `optimize/`。

## 待機中の空回りの解消（2026-11-06 続行調査）

停止する最適化候補を先に増やさず、poll の ready FD と WirePlumber の実際の
呼び出し元を絞って調べた。カーネル・既存 OSS のソース・ABI は変更していない。

- inotify はタイマー未発火でも poll のたびに全 watch を stat していた。
  既存100msタイマーの expiration を消費したときだけ再走査する。
  キュー済みイベントの readiness と read はタイマーに関係なく維持する。
- inotify の `FIONREAD` が未実装で、Qt が通知サイズ取得に失敗して read を行わず、
  同じ ready FD を回り続けていた。キューのバイト数を、FD の pin・権限確認・
  インスタンスの lock を保って返す。イベントを消費する操作ではない。
- PipeWire の Flatpak 判定は `/proc/<pid>/root` を開くが、LPR にこの経路がなく、
  権限確定を待つ WirePlumber の GLib idle source が空回りしていた。
  現在の共有 filesystem root を実ディレクトリ FD として開く経路を追加した。
  他プロセスへのアクセスは supervisor の既存 read-credentials 判定を再利用し、
  存在しない PID・zombie・拒否された PID を成功扱いしない。
  mount namespace/chroot や一般的な procfs magic link の実装を追加したわけではない。

[Qt 6.8.3 の inotify consumer](https://raw.githubusercontent.com/qt/qtbase/v6.8.3/src/corelib/io/qfilesystemwatcher_inotify.cpp)
の FIONREAD→read を確認した。PipeWire 1.4.7 / WirePlumber 0.5.10 は Alpine の
APKBUILD に記載されたソースアーカイブと SHA512 を照合し、無編集で参照した。

inotify の未発火100回で stat がゼロ、coalesced tick、キューの非破壊サイズ取得、
部分 read、close/FD再利用、および proc root の存在・権限・readlink を unit test で確認。
QEMU 上でも `tests/lpr_linux_inotify_poll.py` と `tests/lpr_linux_proc_root.py` に成功した。

標準セッションの待機時 QEMU CPU は約408%から約160%に低下した（1コア=100%）。
これはセッション間比較であり、各変更の寄与を独立に測った値ではない。
追加で検討した FS RPC とアプリ poll の待ち登録キャッシュ競合回避は、
CPU が約165%で明確な改善を確認できず、製品には残していない。
診断用の poll/wait カウンタと LD_PRELOAD probe も製品には含めない。

音声については、`wpctl status` の接続・Dummy Output の列挙までは進んだが、
その後 libcamera の `pipe2(O_CLOEXEC|O_DIRECT|O_NONBLOCK)` が EINVAL になり、
WirePlumber が終了する問題が残る。O_DIRECT のパケット境界を無視して成功を返す
変更は行っていない。実音声・Bluetooth の成立は未確認である。
共有カーネルロック／待機登録の負荷も残り、性能問題がすべて解消したとは扱わない。
詳しい測定値・生ログは `.artifacts/plasma-perf/report.md` と `wake/` を参照。

不採用候補を外した最終再起動でも、設定画面を開いた状態の待機CPUは172.27%
（guest139.18% / host kernel31.30% / host user1.80%）。
ウォームアップ後のKonsoleは1.918 / 1.646 / 1.759秒、中央値1.759秒で、
調査開始時3.155秒より観測上44.2%短縮した。
`wake/final-comparison.json` に条件と生の値を保存した。
最終GUIではFirefoxの日本語HTMLとJavaScript:42、パネル、Konsoleのシェル描画を確認。
DBusのpanelIds.length=1、絶対座標クリックでKonsoleへ切り替えられた。
期限付き測定用ScreenSaver inhibitorは終了し、QEMUの標準セッションは稼働中。

## 初回ランチャーの配色探索を削減

初回メニューを約5.34秒で再現した。起動時の一時プローブでは、Adaptiveテーマの
存在しない`plasma/desktoptheme/default/colors`を6,456回探索していた。
同梱のBreeze Lightを選択した同じ診断条件では、この探索が消え、
access総数10,056→3,697、ランチャー事前生成1,236→316msになった。
これは生成区間の比較であり、クリックから表示までの時間とは区別する。

`tools/build_alpine_plasma.py`で`/etc/skel/.config/plasmarc`を用意し、既存の
`plasma-session.sh`が新規ホームにだけ配置する。KDEが生成するkdedefaultsが
システムXDG設定より優先されるため、`/etc/xdg/plasmarc`だけでは成立しなかった。
既存のユーザー設定ファイルとdangling symlinkは上書きしない。
ライト配色が初期値になり、ユーザーは通常の設定画面で変更できる。

カーネルの待機登録検索とQt描画ループの変更候補は、明確な効果を確認できず撤回。
カーネル・ABI・OSSコード・テーマ資産の変更は残していない。
フル再起動の結果と無効にした測定条件は `.artifacts/plasma-perf/menu/report.md`。

最終の軽い画面検出では、同じ通常kernel・標準effects・D3D12 RTX3050・4vCPU/8GiBで
フル再起動して、最初のclick→メニューとアイコン表示がAdaptive3.657秒、
Breeze Light1.976秒だった（各1回、検出幅約0.1秒、観測上46.0%短縮）。
事前にメニューを開く処理は加えていない。連続PNG取得と数秒待ちを使う旧測定は
別条件として分けた。新規profileの初期化と既存テーマ保持も確認した。

## 部分cgroup実装後のelogind再検証

新しいLPR/LPRSと参照側のseed0root・termdを再ビルドしてQEMUで確認した。
追加されたcgroupテストはSupervisorのASAN/UBSAN、およびゲストの階層・所属移動・
fork/exec・poll/epoll/inotify・cleanupがPASS。標準elogind252.24-r1はcgroup v2の
full unified hierarchyを認識して起動し、login1のbus名取得とListSeatsのseat0返却まで通る。
mountの再試行にはNot supportedが残り、全mount形の対応を意味しない。

VT付きCreateSessionは`Seat has no VTs but VT number not 0`で停止した。
seat0.CanTTY=false、/dev/tty0のstat成功に対してaccess(F_OK)は失敗し、
/sys/class/tty/tty0/activeもENOENT。次の対象は既存TERMDのVT情報をaccess/statと
sysfs読取・変更通知へ一貫して公開する経路。udev未起動の警告も残っている。
PAM、TakeControl/TakeDevice、Plasmaのelogindフルセッションは未成立。
詳細・ログは`.artifacts/plasma-elogind/report.md`。検証後はConsoleKit2経路を再起動した。


## elogind の VT 公開とセッション登録

LPR / TERMD と kobox 内の VT support を変更し、既存 Linux VT worker の
実際の sysfs `tty0/active` を read / seek / poll と変更通知付きで公開した。
/dev/tty0 の access と stat の解決も揃えた。カーネル・上流 Linux の変更はない。
TERMD の内部操作は open / seek を関連位置に挿入し、参照側も再ビルドした。
QEMU の VT 切替・往復切替・poll / epoll・dup / fork / exec テストが PASS。

通常の mount は既存 capget の空 capability と FileD の非委譲 mount 権限に合わせて
EPERM に修正した。elogind は標準の container 向け runtime directory 作成へ進み、
seat0.CanTTY=true、VT1 の CreateSession と FIFO FD の受取が成功した。
認証を追加せず、root の診断用 CreateSession 後に標準 Plasma を起動した。
次は TakeControl 内の仮想 TTY FD に対する fchown が ENOENT で停止する。
path chown は成功するが、fd に紐づく inode metadata の経路が不足している。
TakeDevice と elogind の Plasma フルセッションは未成立。GUI は ConsoleKit2 経路へ戻した。
詳細・ログは `.artifacts/plasma-elogind/report.md`。


## elogind: VT inode 修正後のフルセッション

VT FD に FileD の inode 参照を保持し、fstat / fchown / fchmod を同じ inode に接続した。
fork / exec / SCM_RIGHTS と unlink 後の保持を QEMU で検証した。
/proc/self/fd/N を経由する chmod / chown も FD へ接続し、VT 復元時のエラーを解消した。
TTY backend と Unix FD 転送の内部形式には、この inode escrow の参照を追加し、
参照側を再ビルドした。カーネル・上流 OSS・cgroup 機能には変更を加えていない。

`tests/lpr_linux_plasma_elogind.py` は root 開発用の再現試験。
既存の sysfs 公開グラフに標準 udev ルールを適用して初期 seat を登録し、
elogind の既存 SYSTEMD_DEVICE_VERIFY_SYSFS=0 設定を daemon のみに指定する。
標準 startplasma-wayland で CreateSession / TakeControl と GPU + 入力3台の
TakeDevice が成功した。D3D12 RTX 3050、絶対マウスのメニュー操作、
キーボードでの Konsole 起動・コマンド実行を確認した。
通常ログアウトは exit0、デバイス4台と control の解放、VT_AUTO / KD_TEXT / mode0620 の復元まで確認。
PAM・認証・非root login・udev RUN と hotplug の全経路はこの試験の対象外。
補助コマンド libinput-device-group の終了待ちも別の未解決点としてログを残した。
詳細は `.artifacts/plasma-elogind-fchown/report.md`。

## RX 9060 XT 実機（2026-11-06）

SystemRescue から SSD 側127,240項目、EFI 側29項目と BOOTFS 全21項目を
読み取り、現在の成果物と照合した。rootfs のコピーや再インストールは行っていない。
旧 `storage_boot` と新 `seed0root` の組み合わせは起動情報の形式が一致せず、
コンソール準備前に停止する。新 FileD と旧 storage sandbox の組み合わせにも
起動形式の不一致があり、両方を QEMU で再現した。
storage_boot・FileD・seed0root・ストレージ一式と PARTUUID / FS 種別を揃えた
BOOTFS、および関連 native サービスとデバイス sandbox をまとめて更新した。
カーネル、musl、Mesa は保持した。実機と同じカーネル / INITAPP でも QEMU の
シェル・VT 試験・elogind 経由 Plasma と D3D12 描画が成立した。

実機では `/run/user` が0777で作られ、elogind が拒否したため0755へ修正した。
実機の inittab と `pack/installer-rootfs/inittab` に再起動後の設定を反映した。

さらに、約9.8 MBの画面用 BO を CPU マップする際、互換レイヤーが非可視 VRAM
から GTT へ移して固定し、その後の AMDGPU display pin が EINVAL になっていた。
`kobox/gem/drm_mapping.c` で、VRAM の native CPU view を公開する前に、既存の
reservation 内で CPU 可視かつ連続した VRAM 配置を確保するよう変更した。
既に固定された非適合配置は移動せず拒否し、各 PFN の PCI BAR 検証と fence 待ち、
解放時の lease 寿命管理を維持する。上流 Linux と ABI は変更していない。

修正後、実機の CRTC は1920x1200、mode_valid=1、buffer_id非零となり、
KWin は RX 9060 XT の radeonsi / gfx1200 で OpenGL compositing を報告した。
観測中の atomic modeset / framebuffer pin 失敗は0件。Konsole と配下の bash も起動した。
Spectacle で実機1920x1200のデスクトップと Konsole のスクリーンショットも取得・確認した。
時計は Asia/Tokyo（JST）へ設定した。ただし実機モニタは「信号あり・黒画面」との報告。
スクリーンショットと有効な CRTC だけでは物理表示成功とは扱えず、出力の調査を継続中。
mapping release の失敗後再試行、DMA-BUF sync、split-unmap / fixed replacement の
既存単体試験は通過した。PAM・非rootログインはこの root 開発用セッションの対象外。

比較結果と実機ログは `.artifacts/plasma-physical/`、当時の GPU 差分は `visible-vram/`。

追加の実機確認では、モニタの入力信号は1920x1200であり、CPUで書いた線形
XRGB8888バッファの横帯・格子は正常に表示された（ユーザー確認）。一方、Plasmaは
GFX12 tiled modifierを使うと位置ずれ・重複を起こす。`KWIN_DRM_USE_MODIFIERS=0`
でも暗黙のGBM割り当てがtiledになるため、線形形式の検証にはならない。
現在、koboxのplane IN_FORMATS通知だけをGFX12で線形に絞る検証版を準備中。
これは原因切り分け段階であり、GPU描画と実機モニタ表示の両方を確認するまで未完了。

線形形式を選ばせた実機Plasmaでも、位置ずれ・重複・ちらつきは変わらなかった
（ユーザー確認）。実際のFB modifier=0、radeonsiのOpenGL描画を確認済み。
カーソルは線形化の前後とも正常。したがってタイル形式だけを原因とする見立ては棄却し、
線形限定の検証用ソース変更は撤去した。次はGPU描画後の単一バッファ表示と、
バッファ配置・同期・切り替えを比較する。現在ロード中の検証モジュールにはまだ
線形限定が残るため、次のGPUモジュール更新時に通常の形式通知へ戻す。

実機の追加比較：Xfceは正常とのユーザー報告。KWinをSIGSTOPで一時停止すると
ちらつきは止まるが位置ずれは残る。KWinの実際の表示FBをGETFB2→PRIME→EGLで
GPU読み戻しすると中央ロゴは正しく、通常スクリーンショットだけの観測ではない。
同じ主画面プレーン59・同じARGB2101010でも、CPU mapping済みdumb BOによる
GPU色帯は正常だった。CPU mappingしないGBM BOの静止表示では、白い帯の上端だけが
黒く欠ける（ユーザー確認、白い帯全体の欠落・色の取り違えではない）。その実際のFBを
GPU読み戻しした画像には欠けがない。配置先と表示参照先の比較のため、koboxの既存
GETFB2処理で取得済みGEM objectのTTM配置を最大16回記録する診断版を配置した。
ビルド96.4秒、既存property visibility / mapping release試験は通過。26ファイルの整合性を
確認し4ファイル差分を配置済み。実機の電源入れ直し待ち。上流・PachaOS kernel・ABIの
変更なし。今回の診断版は線形限定を含まず、通常のmodifier通知へ戻している。

Plasmaなしでも再現する最小テストを作成。事前に同じ色帯・格子をGPU描画した
2枚のGBM線形ARGB2101010バッファ（FB132/133）を、追加描画なしで10Hzの
NONBLOCK|PAGE_FLIP_EVENT atomic commitで交互表示すると、正常フレームと崩れる
フレームが交互に出る（ユーザー確認）。テストをSIGSTOPしてちらつきを停止した。
初版配置診断は__symbol_getが非GPLONLYのDRM exportを拒否し、配置ログを出せなかった。
kobox自身のGEM provider内で診断を行うGPL hookへ変更し、resource.startと実際のbuddy
block resolverの先頭・末尾PFNを比較する診断版を配置。ビルド95.0秒、26ファイル検証、
5ファイル差分。実機での診断ログ取得は電源入れ直し後に行う。これ自体は表示の修正ではない。

配置診断が取得でき、FB132の2250ページでresource.start=0xf36に対し実際の
最初のページはBAR相対0x1000、末尾は0xec9と非連続だった。連続配置の印は付いていた。
FB133はstart=0x2000、先頭0x2000、末尾0x28c9と一致し、これに固定すると実機表示も正常
（ユーザー確認）。互換レイヤーのCPU mapping経路がTTM_PL_FLAG_CONTIGUOUSだけを要求し、
AMDGPUのbuddy確保モードを決めるBO側AMDGPU_GEM_CREATE_VRAM_CONTIGUOUSを設定して
いない問題を特定。以前の検証は各ページがBAR内にあることしか見ず、誤った連続印を見逃した。

kobox/gem/drm_mapping.cで、unmodifiedのAMDGPU private headerに基づきBO側の条件も設定して
validateし、実際の全PFNがBAR0+resource.start+indexと一致することを確認するよう修正した。
失敗時は今回追加したBOフラグを戻す。kobox/gem/Makefileでその実ヘッダのincludeパスだけ追加。
上流OSS・PachaOS kernel・クライアントABIは変更なし。実機で観測した分散配置を回帰テストに使い、
新しい全ページ検証と既存mapping release試験は通過。ビルド95.0秒、26ファイル検証済み、
4ファイル・92160バイトの差分を実機配置した。修正版を読み込む電源入れ直しと実機再検証待ち。

修正版の実機検証結果：2枚のバッファがそれぞれstart=0x1000／0x2000と実際の
先頭PFNに一致し、末尾も2250ページ分の連続範囲と一致した。10Hz切り替え中の
位置ずれ・上端の黒い欠け・ちらつきはすべて解消（ユーザー確認）。続けて通常の
elogind→startplasma-waylandで起動し、ロゴ・デスクトップ・Konsoleも正常表示
（ユーザー確認）。1920x1200、RX9060XT radeonsi/gfx1200 OpenGL4.6、実FBは
ARGB2101010・modifier0x0200000000082305（通常のタイル＋DCC）。線形限定や
KWIN_DRMの起動回避設定は不要だった。表示の恒久修正はkoboxのCPU mapping処理に限定。
一時診断hookと配置ログはソースから撤去した。通常版ビルド95.2秒、GPU関連26ファイルの
整合性を確認して次回起動用に配置済み（`contiguous-bo-clean/`）。動作中のPlasmaは維持した。
表示修正の機能コードは実機確認済み版と同じ。回帰・mapping release・property visibility試験が通過。


### 2026-11-06: CPU・メモリの実測値を公開

スケジューラが確定した実行区間を CPU・スレッド・プロセスごとに累積し、
読み取り中の未確定区間も加えて取得する。プロセス世代の所有権に結び付け、
終了したスレッドの時間も保持する。既存 CLOCK 系 syscall の時計セレクタと、
INSPECT 権限が必要なプロセス FD の typed ioctl を使用し、syscall 番号や
既存 SYSTEM_INFO の32バイト構造体は変更しない。

LPR は `/proc/stat`、`/proc/uptime`、`/proc/<pid>/stat`・`status`・`statm`、
Linux のプロセス／スレッド CPU 時計に接続する。CPU は総実行時間を計測し、
ユーザー／カーネル別の区分はまだない。`/proc/stat` と pid stat では user に
総時間を置くため、総使用率は利用できるが user/system の内訳には使えない。
割り込み数・コンテキスト切替数など未計測の数値を固定値で捏造しない。
メモリは VMA と予約範囲の和集合、実際の present ページを集計し、デバイス
mapping を RAM RSS から除外する。共有ページの按分（PSS）は未対応。

QEMU の4 CPUで、待機2秒のプロセス時間は約0.001秒、負荷2秒で約2秒増加した。
32 MiB を fault-in すると RSS が8192ページ増え、unmap 後に戻ることを確認。
Plasma 同時稼働時にも CPU時計と proc ticks の一致、同じメモリ検証が通った。
相対 open の既存不具合も修正し、`chdir("/proc")` 後の stat と
`openat(procfd, "stat", ...)`、BusyBox `top -b -n 1` の表示を確認した。
QEMU Plasma の renderer は virgl (D3D12 (NVIDIA GeForce RTX 3050))。

実機は SystemRescue から kernel・LPR・lpr_supervisor の3ファイルを更新済み。
変更前ファイルは `/var/cache/pacha-metrics-20261106/`、旧カーネルは ESP の
`KERNEL.PRE-METRICS.ELF` に保存した。実機の再起動後の検証は継続中。

検証: scheduler 関連15件、process世代再利用1件、実ページテーブル／device除外2件、
runtime clock4件、proc snapshot（ASan/UBSan）、supervisor control・process control・
exec lifetime、および `tests/lpr_linux_resource_metrics.py` による実行時検証。


### 2026-11-11: tick 時計環境での SSH 停止を再現し修正

実機に追加のコマンド診断を依頼する前に、更新前配布物の LPR／supervisor、
実機に反映した native-manifest、Dropbear をローカルで照合した。ネットワーク
サービスと Dropbear は QEMU のものと同一ハッシュ。24 CPU、KVM pvclock、HPET
各構成を切り分け、`-cpu host,kvm=off,invtsc=on -no-hpet` で、校正済み BSP TSC
を使う `monotonic=tick high-resolution=0` 起動に成功した。この環境で更新版は
TCP接続だけ成立し Dropbear は `Not backgrounding` のまま、Python の
`time.process_time()` も戻らなかった。

Dropbear は通常起動時には接続処理用 `seedrandom()` を呼ばず、accept の後、
fork と `Child connection from` ログより前に呼ぶ。その中の `clock()` が
Linux CLOCK_PROCESS_CPUTIME_ID に進む。新しい kernel CPU observation が
`realtime_clock.monotonicNs()==null` を NOT_READY にしていたため、LPR が
永久再試行し、接続処理も進まなくなった。

修正は `scheduler_connection.zig` の観測3経路に限定。高精度時計がない場合、
既存 scheduler の timer accounting で確定済みの CPU 時間を返し、未計測の
pending だけ省略する。ABI、課金、checkpoint、所有権、lock順は変更しない。
カーネル規約に従った変更前・変更後レビュー済み。null-clock時にも非ゼロの
CPU/process/thread counter を保持し、時計復帰後に pending が加算される
fixture を含め関連15テストが通った。同じ tick QEMU で修正後は CPU 時計が
戻り、SSH banner・鍵交換・公開鍵認証まで進んだ。sleep/busy、32 MiB の
RSS増減、thread CPU、exec CPU保持の統合検証も通った。

修正 ELF の SHA256 は `c079252ed692b9d5976d85e64269e0e5e9157853f3872918ec3403070ee71521`。
`.artifacts/metrics/resume-20261111/` に前後ログ、テスト、結果と実機更新スクリプトを保存。
console-shell の SSH は credential_rights=0 のため認証後 setgid で拒否される
別制約があり、標準 physical-desktop 起動の SSH シェルと実機適用は継続確認中。


2026-11-11 実機検証完了: SystemRescueでSSD UUID、LPR/supervisor、INITAPP、旧kernelを
照合し、修正版kernelだけ適用・readback SHA一致を確認。PachaOS再起動後、SSHの
認証・シェル・コマンド実行が復旧した。実機で待機2秒のCPU増分0、負荷2.001秒の
CPU増分1.996秒、RSSは32 MiB確保で8192ページ増え解放後に戻った。thread/exec
検証もPASS。GPU probe準備後に標準elogind→Plasmaを起動し、KonsoleとSystem
Monitorを開いた。KDEセンサーはCPU全体4.34→3.39→1.84%、CPU0 55.3→31.3→19.2%、
物理メモリ使用量を毎秒更新し、総量34,154,131,456bytesを返した。KWin rendererは
radeonsi gfx1200、hardware compositing active。実機を稼働状態で残している。
CPU user/system別の内訳とsystemd依存のApplications分類は未対応。Processes画面と
topでCPU/RAMを確認できる。今回のSSH回帰とCPU/RAM計測の実機確認は完了。


2026-11-11 表示追確認: ユーザーからポインターだけ見えるとの報告。プロセス／センサー
正常だけで表示完了と判断したのは不十分だった。調査時に画面ロックとDPMS offを確認し、
実際の全CRTCがACTIVE=0、scanout FBなし、画面キャプチャーもtimeoutだった。
標準の `loginctl unlock-session c1` と `kscreen-doctor --dpms on` 後はDPMS=0、
CRTC86 ACTIVE=1、1920x1200のtiled+DCC FB136に戻り、キャプチャーでデスクトップ・
Konsole・CPUグラフを確認。KDE既存の `kde-inhibit --power --screenSaver /bin/sleep 3600`
を当該セッションで起動し、HasInhibit=true／ScreenSaverActive=falseを確認した。
永続的な電源・ロック設定は変更していない。実モニタの表示はユーザー確認待ち。

表示復帰について、ユーザーから「正常に表示された」と実モニタ確認を得た。


### 2026-11-11: 画面オフからの入力復帰を個別検証

手動dpms onと入力復帰は異なるため、evdevの入力とDRM CRTC ACTIVEを同時に観測する
`tests/lpr_linux_dpms_wake.py` を追加した。OFF確認後にだけ入力を与え、測定結果を
出してからfinallyで画面をオンへ戻す。キーコード・入力内容は記録しない。
実機の既存Plasmaセッションは作業開始時に終了済みだったため、標準elogind経路で
起動し直した。1時間の抑止は解除した状態で検証した。

D3D12/RTX3050のQEMUでは、絶対マウスEV_ABS2件、キーEV_KEY2件、画面ロック併用時の
マウスEV_ABS2件で、実際のCRTC37がACTIVEへ復帰した。入力なしの対照試験では
復帰せず、timeout後にだけcleanupが画面をオンへ戻した。
実機はOFF確認後、マウスEV_REL17件によってCRTC86がACTIVEに戻りPASSした。
ユーザーからも「今回は戻りました」と表示復帰の確認を得た。

前回の復帰しない状態はこの検証で再現していない。今回productionコードの追加修正は
しておらず、恒久修正済みとは扱わない。結果と再現用プローブを
`.artifacts/metrics/dpms-wake/` に保存した。

### アプリ起動のクリック計測（2026-11-11）

QEMU を hvc0 から操作し、標準 elogind / Plasma セッションを起動、絶対座標の
QMP マウスでランチャーをクリックしてホスト上の画面を約53 ms間隔で記録した。
4 vCPU / 8 GiB、KWin の renderer は virgl / D3D12 / RTX 3050。
Dolphin のクリックから最初のウィンドウ描画まで6.68〜7.59秒を再現した。
プロセス生成、最初のバッファ、内容の読み込み完了や操作可能になる時刻とは区別する。
実機で報告された NetSurf の7秒と SSH 無応答の条件はまだ再現していない。
実機は再起動後 SSH と KWin の D-Bus Ping が応答している。

既存の診断用カーネルで、追加操作なしの8秒間に FD_GET_INFO が440,269回発生した。
保存された syscall 復帰位置は主に NetD の syscall wrapper に一致する。
NetD の空き FD 確認が16〜255番を逐次問い合わせていたため、既存の
`pacha_fd_table(0, ...)` で現在の空き数を一括取得するよう変更した。
受信・保持・新規作成する FD の分を考慮し、次の IPC 受信余地を維持する。
256番以降へ拡張済みの表にも対応し、予約ではなく従来どおり事前観測として扱う。
カーネル・ABI の変更はない。境界値・受信 FD の解放分・表拡張・問い合わせ失敗を
含む unit、および関連する通信・attachment の検証5件が通った。
修正版の別の8秒間では FD_GET_INFO は48,883回へ減少した（約89%減）。

ただし、これはアプリ起動時間の89%短縮を意味しない。パネル表示後の待機を15秒に
揃えた最初の旧版／修正版比較では、Dolphin は5.77→5.32秒、Firefox は11.83→11.06秒、
NetSurf は2.18→3.04秒で、全アプリの高速化を確認できていない。
D-Bus の診断では返答を対応付けられた43件の最長が約16 msで、この試行では
数秒の返答タイムアウトを確認していない。1 vCPUではDolphinが約11.5秒となり、
CPU数を減らすだけでも改善しなかった。実機への性能候補の反映はまだ行っていない。

自動起動・絶対座標クリック・生フレーム・旧版／修正版の詳細と除外した試行は
`.artifacts/app-startup/report.md`、`boot-bench.py`、`click-record.py` に保存した。
効果が安定しなかったカーネルの2候補は採用せず、自分の差分だけを取り除いた。

### 起動高速化の続行調査（2026-11-11）

NetD の NIC callback は socket RPC ごとにも呼ばれるため、受信通知も継続受信も
ない場合の INFO/READ を既存10msタイマーの頻度に抑えた。受信通知・満杯バッチの
継続は即時処理し、RXとプロセス終了の確認は2要素のFD_POLLにまとめた。
最初の抑制版の同条件8秒計測ではIPC_RECVが129,618→69,989回、K保持サイクルが
約10%減少した。これはアプリ起動の短縮率ではない。まとめたpoll版でもUDPの
静穏後・バースト受信と512KiB TCPの完全一致を確認した。

標準Alpine構築ではAPK triggerが無効なので、GTKアイコンキャッシュの生成・検証を
rootfs deduplicationより前に追加した。固定653 APKのフル構築が成功し、Breezeの
キャッシュはゲスト内生成とハッシュが一致した。実機には不足していたBreezeの
キャッシュだけを生成し、kernel/LPR/NetDの差し替えや再起動は行っていない。

LPRの古いWAKE→REQUEUE代用は通常WAKEへ整理した。両経路のwaiter公開処理を
レビューし、通常WAKE固有の不具合の根拠はなかった。単回の速度差を理由に代用へ
戻さず、private/shared各8 waiterの単独wakeとping-pongの実行検証を追加した。
この整理そのものによる速度向上は未確認。

通常kernel・D3D12・4vCPU・15秒待機では、Dolphin約5.2秒、NetSurf約3.1秒、
Firefox約11.2秒のクリック→初回表示を記録した。NetSurfの同一セッション再起動は
約1.4秒になり、起動スクリプト／直接GTK起動のABBA比較では大差がなかった。
一時desktop設定は復元済み。Dolphinは再起動でも約5秒かかり、毎回約4,200の
パス・ディレクトリ操作と約950のfile mmapが残る。診断出力や追加パス集計を
有効にした試行は、通常版の速度比較から分ける。panelが描画されなかった起動も
有効な高速化比較には含めない。詳細は `.artifacts/app-startup/report.md`。

標準GTK/GIO module cacheも追加した。実機で不足していた入力moduleとGIOのcacheを
標準query toolで生成・検証し、導入済みの追加moduleも索引へ残した。構築時には
固定APK内のquery toolをそのlibraryで実行し、生成された絶対pathから作業directoryを
除く。画像loader、入力module、GIO moduleの未登録を検出する。
GTKは入力moduleのcacheがなければbuiltinへfallbackするため、これは入力方式の
発見にも必要な構成修正である。QEMU同一sessionのoff/on/on/off計測は
NetSurf 1.634/1.276/1.434/1.583秒で、各2回の平均では約16%短縮した。
一方でフル再起動後の初回起動には明確な改善がなく、両者を混同しない。

追加の比較用に `-Dlimine-optimize=ReleaseFast` を用意した。既定値はReleaseSmall。
通常entryだけでなくshared boot APIにも同じ指定を渡す。明示指定時にはこれを共有
するdiagnostic targetのbackendにも影響する。カーネル実装・ABIの変更はしない。
規約全文を読み、変更前・変更後の独立レビューを実施した。速度最適化でinline化
されたXState境界はopcode・owner・完全なDWARF chainで識別し、CPU検査は消える
内部helperから実際のexported入口のclosure検査へ範囲を拡大した。stack検査は
独立レビュー済みのexact fingerprintを追加し、未知の命令・境界・RSP変更は拒否する。
Small/Fastとも既存3 machine-code gateが通過し、negative fixtureを含む20 testsも通過。
Fastの最初のQEMU実行ではPlasma・3 apps、private/shared単独wake、fork/COW保護、
UDP/TCP完全一致が通過した。実機反映はまだ行わず、同条件の反復比較を続ける。


### 2026-11-11 QEMU: Xfce と Plasma のクリック起点比較

同一の Fast+log-ring カーネル・アプリ・Mesa・root image、4 vCPU / 8 GiB、D3D12 RTX3050、640×480、hvc0 起動、絶対マウスで比較。標準 Xfce/X11 と標準 Plasma/Wayland を elogind 経由で起動し、クリックから最初の描画までを記録した。アプリ等8ファイルのハッシュは測定後に一致を確認し、測定前の事前読み込みを避けた。

| アプリ | Xfce 初回 / 2回目 | Plasma 初回 / 2回目 |
|---|---:|---:|
| NetSurf | 1.10 / 0.80 秒 | 2.52 / 1.32 秒 |
| Firefox | 8.35 / 3.15 秒 | 10.15 / 3.68 秒 |
| Dolphin | 5.37 / 2.63 秒 | 4.68 / 3.88 秒 |

主データは完走した1組で、初回は新規VM起動後の初回プロセス起動（ブラウザプロファイルとホストキャッシュは保持）。準備中にファイル照合で温まった試行、異常終了、操作不成立は除外した。同一Plasma内のNetSurf W/X/X/W追加検証でもX11化だけでは差が解消せず、WaylandクライアントだけやKWinのCPU負荷を原因と断定できない。検証用ランチャーは削除済み。厳密な時刻幅・画像・失敗ログ・条件は `.artifacts/app-startup/desktop-comparison/` に保存。

実機の更新はSystemRescueでESP/rootfsの対象・ハッシュを確認して実施し、元のカーネルログ機能と正常版カーネルのLimine退避エントリを維持した。更新後のSSH、標準Plasma、radeonsi/gfx1200合成とデスクトップ画像を確認済み。QEMU比較に伴うXfceパッケージ追加は実機には適用していない。
