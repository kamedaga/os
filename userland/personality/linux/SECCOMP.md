# 現行 LPR の seccomp

[build_lpr.py](build_lpr.py) で作る LPR は、zpoline を通る Linux syscall に
[seccomp フィルター](src/seccomp.c) を適用する。ゲストと LPR は同じアドレス空間を使う。
実行経路は起動時に選び、最初の strict または filter 登録成功時に警告する。

| 環境 | Linux syscall | 警告の識別文字列 |
|---|---|---|
| PKU・OSPKE あり | zpoline と直接の SYSCALL をカーネルから LPR に転送 | `uses PKU and syscall interception` |
| それ以外 | zpoline を経由した呼出しに適用 | `without PKU isolation` |

## 保護範囲

PKU 対応時は、最初のゲスト命令から [thread.enter](../../../pacha_docs/kernel/thread.md)
を使う。ゲストは鍵 1、LPR のデータ・スタックとゼロページは鍵 0 に置く。
ゲスト中の SYSCALL はカーネルが保存した GS と入口へ戻る。ゼロページの
SYSCALL だけは、ゲストスタック上の call の戻り番地を検査して取り出す。
ネイティブ syscall への転送可否はゲストの PKRU や GS に依存しない。

PKU は命令フェッチを制限しない。LPR の実行セグメントはビルド時に検査する。
ゲストコードは RX 公開前に隣接する実行ページとの境界も含めて WRPKRU を検査する。
FileD のコード像に含まれる glibc の pkey_set などは、命令位置が確定した場合に
私有コピー内でトラップに変える。共有元は変更しない。同時に書込みと実行を許す
写像は拒否する。JIT は匿名私有 RW から検査後に RX へ移す。

**信頼できないプログラムの完全な隔離は未保証。** LPR はゲストの引数を
両方の鍵が開いた状態で扱う。直接のバッファや iovec、信号フレームの検査を行うが、
全 syscall の入れ子のポインタ、別スレッドによる写像変更と使用時点の競合は
網羅していない。このため PKU 対応時にも警告を出す。
[旧 isolated 版](runtime/ISOLATION.md) は異なる実装である。

## フィルターの動作

- `seccomp(2)` と `PR_SET_SECCOMP` を受け付ける。filter の登録には
  no_new_privs または実効 CAP_SYS_ADMIN が必要。入力はコピーしてから cBPF を検証する。
- `PR_GET_SECCOMP` と自プロセスの `/proc/self/status` は互換層での設定を示す。
  別プロセスのフィルター状態は取得できない。
- TSYNC は作成中のスレッドも含めて互換性を先に検査する。資格情報はスレッド固有の
  Supervisor 端点を使うため、同期対象の no_new_privs は次の syscall の実行前に反映する。
- fork と exec で継承する。Task 交換時は既存の引数領域に命令列を古い順に詰め、
  新しい LPR で再検証する。文字列・フィルター・継承 FD の合計が 128 KiB の
  転送領域に収まらなければ exec は E2BIG になる。
- 通知リスナーとトレーサーは未実装。USER_NOTIF の利用可否照会は EOPNOTSUPP、
  USER_NOTIF と TRACE の判定は ENOSYS を返す。

## 試験

リポジトリのルートで `bash userland/personality/linux/tests/run-seccomp-bpf-test.sh`
を実行すると、検証器とインタープリターをホスト Linux と比較できる。
CLI 用 rootfs を再ビルドすると [ゲスト試験](tests/seccomp_guest_test.c) が入る。
一般ユーザーのシェルで `/bin/seccomp-test run` を実行する。
[CLI 統合試験](tests/integration/cli_test.py) は終了コードと警告を検査する。
PKU 対応時は errno 試験内で RDPKRU、実行時に生成した直接 SYSCALL の判定、
WRPKRU を含む匿名ページの RX 変更拒否と権限の巻き戻しも確認する。
`bash userland/personality/linux/tests/run-wrpkru-rewrite-test.sh` は
命令境界が一致する場合と即値中のバイト列を区別して検査する。
