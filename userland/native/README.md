# Native サービス用ライブラリ

リポジトリ直下で次を実行する。CMake 3.20 以上、Ninja、Clang、Python 3.9 以上を使う。

```sh
out="$PWD/.artifacts/native-libs"
cmake -S userland/native -B "$out/build" -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_INSTALL_PREFIX="$out/sdk"
cmake --build "$out/build" --target install
```

`sdk/include` をインクルードパスに加え、`libcapsule.a`、`libipc.a`、
`libpacha.a`、[native musl](../../musl/pachaos/README.md) の順でリンクする。
各ライブラリの CMake から個別にもビルドできる。旧サービスが直接参照する
各ディレクトリの `include/`、`src/` は新しいターゲットの入力に含めない。

## libpacha

`<pacha/native.h>` と実装を [calls.def](../../abi/include/pacha/calls.def) から生成する。
関数名は `pacha_sys_入口名_操作名`。対象がある場合は先頭に FD を渡し、
入力構造体は値、出力はポインタで渡す。たとえば次のように使う。

```c
struct pacha_system_info info;
int64_t status = pacha_sys_system_info(&info);
if (status < 0) return status;
```

戻り値はカーネルの値を保つ。負ならエラーで、成功時には FD 番号やバイト数が
返る操作もある。errno は更新しない。構造体内部のリストやバッファは呼出側で
用意し、復帰まで有効に保つ。リスト先頭は8バイト境界にそろえる。
memory.map の出力容量は要素数、system.random と system.log_read はバイト数で指定する。
thread.sched_get は `struct pacha_schedule` の先頭にヘッダー、続いてCPUマスクを返す。

### 複数FDの監視

`pacha_sys_wait_bind` で空の購読を作成し、`pacha_sys_wait_control` で対象を登録する。
登録には対象FDの WAIT と購読の CONTROL が必要になる。購読は他のThreadと共有できる。

```c
int set = pacha_sys_wait_bind((struct pacha_create){
    PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT | PACHA_R_CANCEL
});
if (set < 0) return set;
struct pacha_watch_control watch = {
    .operation = PACHA_WATCH_ADD, .fd = endpoint,
    .conditions = PACHA_READABLE, .cookie = 42
};
int rc = pacha_sys_wait_control(set, watch);
if (!rc) {
    struct pacha_event events[PACHA_BATCH];
    rc = pacha_sys_wait_next(set, (struct pacha_value){PACHA_FOREVER}, events, PACHA_BATCH);
    /* rc が正なら events[0..rc) の cookie と events を処理する。 */
}
pacha_sys_fd_close(set);
return rc;
```

出力容量はイベント数で指定する。登録数が16を超える場合も同じ購読で待ち続けられる。
条件の変更には PACHA_WATCH_MOD、解除には PACHA_WATCH_DEL を使う。
対象FDのcloseでも登録は消える。別Threadに既に返ったcookieの寿命は呼出側が管理する。
[FileDの利用例](../filed/src/subscription.c) と [通知規則](../../pacha_docs/kernel/kernel-structure.md#wait-abi) を参照。

## libipc

[公開API](../libipc/native/include/pacha/channel.h) と [サービス例](tests/service.c) を参照。

- `ipc_message` と `ipc_attach` で最大64バイト、FD 4個のメッセージを作る。
  送信FDには TRANSFER と渡す権限が必要。送信後も元のFDは送信者が所有する。
- `struct ipc_inbox box = IPC_INBOX_INIT;` で受信箱を初期化する。
  成功時は `box.delivery.message` を読む。継続して使うFDを `ipc_detach` で取り出し、
  最後に `ipc_release` で残りのFDと返信権を閉じる。受信箱を複製しない。
- `ipc_call` が失敗しても `PACHA_DELIVERED` が立っていれば相手は要求を受領済み。
  `ipc_reply_receive` の次の受信箱に `PACHA_REPLIED` が立っていれば返信は確定済み。
  この場合は受信だけを再試行する。フラグは受信箱を再利用する前に確認する。
- 待機期限は単調時計の絶対ナノ秒。0 はポーリング、`PACHA_FOREVER` は無期限。
  `ipc_take` は指定した通知ビットを取り出す。

## libcapsule

`capsule_spec.placement` を省略すると、呼出元の Job と既定 Factory を使う。
`struct capsule_placement` は Job FD と Factory FD を独立に指定する。各値は
`PACHA_NO_FD` で継承を指定できる。子 Task、初期 Thread、ELF と追加データの
配置用メモリに同じ課金先を使う。指定した管理 FD は子の初期 FD 表に追加されない。

[公開API](../libcapsule/native/include/pacha/capsule.h) と [監督役の例](tests/supervisor.c) を参照。

`capsule_spec` に8バイト境界の静的 x86-64 ET_EXEC、長さ、サービス名、CPU番号を指定する。
ELFの内容は起動中に変更しない。名前は最大255バイトで子の argv[0] になる。
子の自己TaskはFD 3に置き、MAPと指定した追加権限を渡す。残り最大15件は
`capsule_grant` で番号と権限を決める。標準入出力の自動継承はない。

`struct capsule child = CAPSULE_INIT;` を用意し、`capsule_spawn` 成功後は
親が監督用FDを所有する。成功は最初のThreadの開始を意味する。サービスの準備完了は
必要に応じてIPCで確認する。`capsule_wait` は終了値を取得し、`capsule_close` は
監督用FDを閉じる。停止させる場合は `capsule_terminate` を先に呼ぶ。

## QEMU試験

```sh
python3 -B userland/native/tests/boot.py
```

同じ監督用ELFを通常の初期Taskで起動し、SPAWNが拒否されることを確認する。
次に `-Dinitial-elf=...` と `-Dinitial-supervisor=true` を組み合わせて
bootstrap が初期TaskにSPAWNと全CPUの利用を許可する。1・2・4 CPUで子を
最後のCPUに配置し、起動失敗時の回収、停止と再起動、権限を縮小したFDの往復、
返信後の受信失敗、通知、返信放棄、終了値、空きFD数と空きページ数を検査する。
ログの終了値41は親による停止、73は子が返した検査用の値。親は成功時に0を返す。
