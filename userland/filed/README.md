# FileD

[起動設定と権限の渡し方](../../pacha_docs/root-service.md) は root 側を参照。
本番 ELF のソース一覧は [build_storage.py](../storage_boot/build_storage.py) にある。
CMake と pack のどちらからもこのビルダーを呼ぶ。

[サーバーの責務・要求経路・所有権と写像](../../pacha_docs/filed.md)

## 試験範囲

`bash userland/filed/tests/run-abi-tests.sh` は資格情報、ストレージ、セッション、
キャッシュなどをホストで試験する。旧管理プロトコルの [management.c](src/dispatch/management.c)、
Linux LPR、旧 FileD 独自の Pager、デバイス転送は現在の起動用 ELF に含まれない。

ストレージパッケージを指定すると試験用 NVMe から起動する。

```sh
KOBOX_STORAGE_PACKAGE=/path/to/package python3 userland/kobox2_adapter/tests/launch.py
```

[probe.c](../storage_boot/tests/probe.c) は管理要求の拒否、相対パス、専用キューの再接続、
dup、私有・共有写像、40 ファイルの同時利用を検査する。
[receiver.c](../storage_boot/tests/receiver.c) は FileD への受付端を持たず、
別 Task から受け取った複製を元の FD が閉じられた後で読み取る。
