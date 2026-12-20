# Phase 8・9　デバイス委譲とDMA管理

[初期Task](../userland/boot_smoke/device.c)がPCI機能を選んで取得し、IPCで別TaskのドライバにFDを渡す。
ドライバは自分のアドレス空間にレジスタを写像し、割込みをIPC通知で受け取る。DMAには装置専用のIOVA（装置が指定する仮想アドレス）を使う。
現在の起動試験ではQEMUのEDUを検出した場合だけ、試験プログラムが装置を取得する。
レジスタの意味、装置固有の初期化、割込み原因の消去はドライバが担当する。
PCIのデコード、CPUとIOMMUのページ表、割込み先とバスマスタの変更は、別Taskや物理メモリに影響するためカーネルで一括して検査する。

## 所有権

```mermaid
stateDiagram-v2
    [*] --> Free
    Free --> Owned : claim
    Owned --> Owned : FD複製・IPC転送・MMIOやIRQの派生
    Owned --> Stopping : 最後の参照の解放または廃止
    Stopping --> Free : デコード・バスマスタ停止を確認
    Stopping --> Held : 停止を確認できない
    Owned --> Held : IRQのマスク・再開に失敗
    Free --> Held : BARの復元・読戻しに失敗
```

- 初期TaskのFD 0は自身、FD 1は装置一覧。FD 1には `INSPECT` と `CLAIM` だけを与え、`NO_INHERIT` を立てる。
- `device.claim` は課金とFD枠を確認してからデコードを有効にする。個別の装置には `INSPECT`、`CONFIG`、`MAP`、`IRQ`、`DMA` を選んで与える。複製、転送、フラグ変更はそれぞれ明示する。
- FDを転送するときは権限を縮小できる。IPCのキューにある間も参照を保持する。送信側が自分のFDを閉じれば受信側だけに渡せる。
- MMIO、IRQ、DMA poolは装置を保持し、DMA写像はpoolと元のMemoryを保持する。写像はMMIOを保持する。複数のFDで同じ装置を参照していても、子がなければ `quiesce(RETIRE)` で全複製を廃止できる。古いFDへの操作は `CLOSED` になる。
- Task終了で残ったFDと写像は通常の参照回収を通る。親が終了結果を読むためにTaskのFDを保持していても、全CPUが退去して固定が解けた時点で子のアドレス空間とMMIOへの参照を回収する。
- BARの復元、IRQのマスク、デコードの停止を確認できない機能は、装置の固定表に `Held` を残して隔離する。DMAの停止確認は下記の手順で再試行する。

## ABIの使い方

[操作一覧](kernel-structure.md#device-abi)と[公開型](../abi/include/pacha/device.h)を使う。
装置ごとに隔離の可否と上限を問い合わせられるように、既存の `inspect` に `PACHA_DMA_INFO`（7）を定義した。
syscall番号、操作番号、レコードの大きさは変わらない。

| 操作 | 入出力と条件 |
|---|---|
| `list` | `kind=PACHA_PCI`、`cursor=0` で開始し、`next` が0になるまで続ける。空の一覧は `AGAIN`。IDは `segment << 16` と16ビットのBDFを組み合わせる。`start` は上位16ビットがdevice、下位16ビットがvendor。`attributes` はclassとrevision、`bytes` は設定空間の長さ |
| `claim` | `alloc.amount` にIDを渡す。一つの機能を同時に取得できる所有オブジェクトは一つ。予約機器と安全な範囲を確定できない機器は `DENIED` |
| `inspect` | BAR番号に対して種類、先頭、長さ、属性を返す。64ビットBARは下位の番号を使う。`PACHA_IRQ_INFO` は `attributes` に使用可能な方式、`bytes` にMSI-Xの表の項目数を返す。`PACHA_DMA_INFO` は `kind=PACHA_DMA_WINDOW`、`start` にIOVAの先頭、`bytes` にpool上限（0ならDMA不可）、`attributes` に1写像の上限を返す |
| `access` | `offset` はPCI設定空間内のバイト位置かI/Oポート番号。幅の倍数で、アクセス全体が同じ領域に収まる必要がある。PCI設定書込みは拒否する |
| `mmio` | `range` は単一BAR内の物理範囲で、先頭と長さは4 KiB単位。`attributes=PACHA_UC`。派生FDには `READ`、書込みを許す場合は `WRITE` も渡す。MSI-Xの表とPBAに重なるページは取得できない |
| `buffer` | `DMA` を持つ装置FDが対象。4 KiBの倍数で最大2 MiB。全ページをゼロ初期化した `NO_INHERIT` のMemory FDを返す。IOVAの整列は4 KiB〜2 MiBの2の冪で指定する |
| `pool` | `DMA` を持つ装置FDが対象。`alloc.amount` は4 KiB単位で最大64 MiB。装置あたり1個。派生FDの `DMA` で写像を作り、`CONFIG` で廃止する |
| `map` | `DMA` を持つpool FDが対象。`sources` は `int32_t` のMemory FDを1〜16個。各FDの全ページを列順に連結し、合計2 MiBまで。成功時は戻り値0、出力の `fd` が写像、`iova` が装置用の先頭番地 |
| `enable` | `DMA` を持つ装置FDが対象。1で確定済みの写像すべてを公開し、0で装置からのアクセスを止める。完了確認中は `AGAIN` |
| `irq` | `alloc.amount` に `PACHA_INTX`、`PACHA_MSI`、`PACHA_MSIX_ENTRY(i)` のいずれかを渡す。1機能に1経路。派生FDの `CONFIG` は経路の変更と停止、`WAIT` は件数の確認に使う |
| `route` | `SEND` を持つ端点と非ゼロの通知ビットを登録する。受信側は対の相手で `ipc.take` を使う。単独端点では送受信先が同じ。使用中の変更は `BUSY`、旧配送の排出中は `AGAIN` |
| `ack` | 0で未処理件数を読む。装置側の原因を消去してから処理した件数を渡し、残件数を受け取る。過大な値は `INVALID`。通知は合流するので件数を通知回数から算出しない |
| `quiesce` | `PACHA_IRQ_PAUSE` は通知先を外し件数を破棄する。再開には再度 `route` を使う。`PACHA_RETIRE` はIRQ、DMA写像、poolまたは装置を廃止する。子が残るpool・装置は `BUSY`。DMA写像の廃止は装置単位の停止を伴う |

`memory.map` の `source` にMMIOのFDを渡す。`offset` は派生範囲の先頭から数え、`private_copy` は0にする。
上限に実行権を含められない。装置のページはRAMのフレームを持たず、user copy、pin、COWの対象外となる。
写像中のTaskのcloneは `DENIED`。最後の写像を外すときは[CPUの旧変換を排出](kernel-smp.md)してから参照を返す。

<a id="dma"></a>
## DMAの準備と回収

1. `device.inspect(PACHA_DMA_INFO)` で対応を調べる。DMA権を含めて取得するには、要求元を特定し、割込みと通常転送を隔離できる必要がある。付与できなければ `claim` は `DENIED`。
2. poolを用意し、停止中に写像を追加する。`device.buffer` のほか、全ページが実体化した通常のMemoryも使える。`PACHA_TO_DEVICE` は各FDに `DMA|READ`、`PACHA_FROM_DEVICE` は `DMA|WRITE`、`PACHA_BIDIRECTIONAL` は3権限を要求する。
3. 装置内の古い要求をドライバが排出してから `enable(1)` を呼ぶ。完了後、記述子やキューにIOVAを設定して転送する。レジスタへの投入順序は装置に合わせる。
4. ドライバが新規投入を止め、装置の処理完了を待つ。`enable(0)` で表を撤去してから写像を廃止する。停止だけなら写像FDとIOVAは残り、再開できる。

```mermaid
stateDiagram-v2
    [*] --> Off : poolを作成
    Off --> Off : map・写像の廃止
    Off --> Starting : 開始と停止の操作番号を確保
    Starting --> Starting : 開始確認中に呼出元が再試行
    Starting --> On : 無効化完了とバスマスタ有効化を確認
    Starting --> Stopping : 停止・写像の最後の参照を解放
    On --> Stopping : 停止・写像の廃止
    Stopping --> Off : 遮断と排出を確認
    Starting --> Held : 開始失敗
    Stopping --> Held : 停止失敗
    Held --> Held : 遮断の再試行・完了待ち
    Held --> Off : 対応する停止を確認
    Off --> [*] : 写像がなくなったpoolを廃止
```

[コア](../kernel/core/dma.c)はIOVAを `0x200000` から昇順に管理し、必要な整列を満たす最初の空きに置く。
物理ページの連続性は不要。列の途中でも各バッファの整列を満たす必要がある。
元のページの課金先は変わらず、変換表、固定記録と派生FDの管理費を各生成時のFactoryに計上する。
未実体化ページには `AGAIN`、貸出中や書き戻し中の競合には `BUSY` を返し、途中まで取得した参照と固定を戻す。
装置が書けるページは変更済みと記録する。CPUの仮想写像を外してもDMAの固定は継続する。

[切替処理](../kernel/platform/x86_64/iommu.c)はバスマスタを止め、PCIeの保留転送を確認し、変換表を書き換えてから無効化コマンドを発行する。
編集区間で同時に発行するのは1組。待ち続けず、完了語、HeadとTail、発行元と操作番号を照合する。
開始の `AGAIN` は呼出元が同じ要求を繰り返す。停止の `AGAIN` はCPU 0も処理し、再検査の間隔は1 ms。
保留転送やキューの完了が100 ms以内に確認できない場合は `IO`。最初の失敗を英語で記録する。
最後のFDのcloseやTaskの強制終了でも、停止を確認するまでは元のページ、IOVA、変換表、装置の所有関係と課金を残す。

IRQとDMAは同じPCI CommandのBus Master Enableを使う。MSIが残る状態でDMAを止めた場合、旧変換を排出してからMSI用のバスマスタだけを再開する。
IRQだけを外しても使用中のDMAを止めない。カーネルが保証するのは、撤去した変換を使って返却済みページに到達できないこと。
装置内部のキューに残った命令は装置固有の手順でリセットまたは排出し、新しい所有者が再開する前に確認する。

## 割込みと停止の同期

```mermaid
stateDiagram-v2
    [*] --> Paused : IRQを取得
    Paused --> Active : route
    Active --> Active : 到着・通知・ack
    Active --> Overflow : 件数が32ビットを超過
    Active --> Draining : 停止・端点閉鎖
    Overflow --> Draining : 停止
    Draining --> Paused : CPU 0で旧配送の消滅を確認
    Paused --> [*] : 廃止
```

[割込み前半](../kernel/platform/x86_64/pci_irq.c)は機能ごとに固定したベクタから起動時の表を引く。
INTxはEOI前にマスクする。IOREGSELとIOWINの操作中だけ、割込みを禁止して短い排他を取る。
この間にページ確保、他のロックの取得、CPU応答待ちは行わない。

[件数処理](../kernel/core/device_irq.c)は世代、32ビット件数、飽和フラグを一つの原子語に置く。
前半が停止をまたいだ場合は、比較交換で世代の不一致を検出して加算を捨てる。
飽和時には後段でマスクし、`ack` は `LIMIT` を返す。ドライバは原因の排出後に一時停止して再開する。

CPU 0は通常のスケジューラ処理に戻ってから編集区間で保留分を端点に通知する。
端点の監視数だけを保持し、端点内にIRQのFDが入っても強参照の循環を作らない。
端点のどちらかを閉じると、回収前に監視と経路を外す。既に配送した通知ビットは端点に残り得る。
列挙、資源情報の取得、件数確認はTaskのFD表を保護して並行に進む。

停止側は割込み源をマスクして制御レジスタを読み戻し、配送先CPUに確認を依頼する。
再開はIOAPICの配送状態・Remote IRRとLocal APICのIRR・ISRが空になるまで待つ。
編集区間に他CPUの応答待ちを持ち込まず、再開要求に `AGAIN` を返す。

## 対応するハードウェア

- [ACPI](../kernel/platform/acpi.zig)からMADT、FADT、MCFG、DMAR、IVRSを抽出する。MCFGは最大16窓で、バス番号と物理範囲の重複を拒否する。ECAMの基準は[セグメントのバス0](https://www.kernel.org/doc/html/latest/PCI/acpi-info.html)。MCFGがなければセグメント0をCF8/CFCから列挙する。
- [PCI機能](../kernel/platform/x86_64/pci.c)は最大128個。起動時にBARのデコードを止め、32・64ビットのサイズ確認と復元を行う。再取得時にも配置を照合する。稼働中の再配置とホットプラグは対象外。
- INTxは[DSDTの静的な経路](../kernel/platform/aml.zig)を使う。対象はセグメント0・バス0のPCIルート直下で、[ACPIの `_PRT`](https://uefi.org/sites/default/files/resources/ACPI_Spec_6_4_Jan22.pdf#page=409) が定数のPackageまたはその値を返すメソッドの場合。Sourceが0、全機能共通、GSI 16〜255の直結経路を受け取る。SCI、ISAの上書き先、複数のPCI機能で共有する入力を除く。静的な表が得られずQ35のホストとLPCを確認できた場合は[Q35の配線](https://github.com/qemu/qemu/blob/v8.2.2/hw/isa/lpc_ich9.c)を使う。Link Deviceの設定変更や動的なAMLの評価は扱わない。
- [VT-d](../kernel/platform/x86_64/remap.c)はMSI・MSI-Xの要求元を装置のBDFに、INTxの要求元をIOAPICに固定する。GSIを担当するMADTのIDから[DMARのEnumeration ID](https://cdrdv2-public.intel.com/831418/vt-directed-io-spec.pdf#page=170)を引く。担当と要求元を一意に決定できるピンだけを登録する。開く前に担当の変換表と再マッピングの稼働状態を照合する。
- [AMD-Viの割込み再マッピング](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/specifications/48882_IOMMU.pdf)では、MSI・MSI-Xを使う要求元ごとにDTEから専用の32ビット割込み表を参照する。データの下位11ビットが指定できる2,048項目を確保し、項目0だけに固定の宛先とベクタを設定する。装置のMSI-X表の項目番号とは独立している。
- [QEMU 8.2.2のVT-d実装](https://github.com/qemu/qemu/blob/v8.2.2/hw/i386/intel_iommu.c)は互換形式の割込みをそのまま転送する。TCGで確認した範囲は通常配送、変換表、公開した操作と停止処理。実機での隔離、任意の装置からの不正な要求の遮断は未検証。

### 8042の受信ポート

FADT revision 3以降のIA-PC_BOOT_ARCHが8042を示す場合、device.listのPACHA_I8042で列挙する。
IDはPCIの32ビット識別子と重ならない2の32乗。device.claimで排他取得し、CONFIG権で
0x64の状態と0x60のデータを1バイトずつポーリングする。コントローラの出力設定には
リセット操作が含まれるため、書込みとPCI設定空間へのアクセスを拒否する。
資源種別をPCIの次に追加したので、BAR・割込み・DMA種別を参照するプログラムも共有ヘッダーから再ビルドする。

### 旧実装と実機記録を使った確認

削除前の `2bdbef79:kernel/src/` の `acpi_dmar.zig`、`acpi_ivrs.zig`、`vtd.zig`、`amd_iommu.zig`、`firmware_dma.zig`、`pci.zig`、`tsc_clock.zig`、`lapic.zig` と照合した。
[NEC XC750のDMARとB550のIVRS](../kernel/tests/firmware.zig)は実機由来の入力。PCI設定は記録をもとにした模擬値を含む。

| 確認した構成 | 適用する条件 |
|---|---|
| NECのDRHD 4基、iGPU用RMRR | 既定の `0xfed91000` とThunderboltポート用の `0xfed84000`、`0xfed85000` を区別する。予約のあるGPU側は対象外。既定側のIOAPICとHPETの要求元をPCI委譲から除く |
| B550のIVHD 0x10・0x11併記 | 同一ハードウェアの新しい記述を使う。別名範囲と別名先の両方を除き、特殊な要求元のSysMgtとIOAPICの設定を残す |
| ルートバスのUSB `00:14.0` と共有SRAM `00:14.2` | スロット内を排他し、停止済みのSRAMが同居してもUSBを選べる。転送中、別ユニット所属、他の所有者がいる場合は同時に委譲しない |
| PCIeルートポート直下のNVMe | 直下のバスに単独の `00.0` が存在し、親と子の担当が一致し、ACSで送信元確認・要求と応答のリダイレクト・上流転送を有効化できる場合に限る。未使用バス番号の予約は許す |
| UEFIが残すバスマスタ、MSI能力の位置 | バスマスタ停止後に未完了分の排出を100 msまで待つ。MSIの32/64ビット形式と個別マスクの有無に応じて必要な設定空間長を検査する |
| クロック較正 | [起動時のクロック](kernel-smp.md)はCPUID、ACPI PMタイマー、PITの順で選択する。PITのIRQ0実配送は例外試験用の像で検査する |

[要求元の選別](../kernel/platform/remapper.zig)はセグメント0を対象にする。Intelは最大16基のDRHDについて明示的な機能と直結ポートを既定の担当から除く。予約領域を引き継げないユニットを除外しても、その配下の機能を別の担当に移さない。登録範囲が重複する構成や担当を決定できないRMRRでは委譲を停止する。ユニットごとに5ページを確保し、キュー、発行中の操作、完了語を分離する。AMDは同一ハードウェアのIVHDを一つにまとめ、1基を扱う。

[PCIの隔離判定](../kernel/platform/x86_64/pci_isolation.c)では使用中のATS、PRI、PASID、SR-IOVを除外する。
既に有効なファームウェアの変換表の引継ぎ、予約領域の恒等写像、複数段ブリッジの委譲は対象外。

- VT-dは3段または4段の表を使う。非コヒーレントな表の変更はCLFLUSHで反映する。コンテキストとIOTLBを無効化して、読取り・書込みの両方の排出を要求する。排出機能が欠ける機種ではDMA権を渡さない。[Intel VT-dの無効化と書込み排出](https://cdrdv2-public.intel.com/671081/vt-directed-io-spec.pdf#page=129)に従い、RWBFが設定された機種にも同じ無効化手順を使う。
- [AMD-Vi](../kernel/platform/x86_64/amd_iommu.c)は3段の表と[コヒーレントなアクセス](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/specifications/48882_IOMMU.pdf#page=81)を使う。遮断時はDTEのVを1、TVを0にする。起動時だけ全無効化し、切替時は対象のDTEとドメインを無効化してFlush付きの完了書込みを待つ。
- [QEMU 8.2のAMD-Vi](https://github.com/qemu/qemu/blob/v8.2.2/hw/i386/amd_iommu.c#L549-L568)はコマンドキューの折返しでHeadに末尾の次を残す。Tailが先頭のときだけこの値を受理し、完了語も必ず照合する。

[検証記録](../kernel/tests/README.md)に構成と判定方法を示す。実機での起動、実デバイスの転送とリセットは未確認。

