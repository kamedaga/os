# Factory — 資源の予算と委譲

**Factory は、カーネルが資源を確保するときに費用を記録するオブジェクトである。** 一つの Factory を複数の Task が既定の課金先として共有できる。子 Factory を作ると、親の予算の一部を子専用に確保できる。

[Job](job.md) は一緒に終了させる Task を束ねる。Factory は新たに確保できる資源の量を決める。同じ Factory を使う Task が同じ Job に所属する必要はない。

## 1. 予算の読み方

[公開型](../../abi/include/pacha/factory.h) の `pacha_budget` は二つの独立した上限を表す。片方に余裕があっても、もう片方の不足は補えない。

| 枠 | フィールド | 単位 | 主な対象 |
|---|---|---|---|
| K | `bytes` | バイト | Task、Thread、FD 表、ページテーブル、待機記録、子 Factory 本体 |
| U | `pages` | 4 KiB の物理ページ | 匿名ページ、共有メモリの実体、DMA 用 RAM |

`factory.query` は次の四つの値を K と U の両方について返す。

| フィールド | 意味 |
|---|---|
| `limit` | この Factory が使える総量 |
| `used` | 確定した課金。物理的な回収を待っている資源も含む |
| `pending` | 予約済みで、確定または取消を待っている量 |
| `delegated` | 回収していない直下の子 Factory の上限の合計 |

各枠で以下が成立する。

```text
used + pending + delegated <= limit
新たに予約できる量 = limit - used - pending - delegated
```

カーネルは各項を順に差し引いて残量を検査する。要求量が整数の上限に近くても、加算の桁あふれで審査を通過しない。照会値はその時点の内訳であり、次の確保まで残額を予約する効力はない。

### 例　セッションに 1 GiB の U を割り当てる

```text
Session Factory                262,144 pages
├── Supervisor Factory           8,192 pages
│   └── lpr_supervisor
└── Workload Factory           253,952 pages
    ├── shell
    ├── browser
    └── editor
```

両方の子を作成すると Session の U は全額が delegated に入る。Workload で 4,096 ページを使用し、さらに 16 ページを予約したときの例を示す。

| Factory | limit | used | pending | delegated | 残り |
|---|---:|---:|---:|---:|---:|
| Session | 262,144 | 0 | 0 | 262,144 | 0 |
| Supervisor | 8,192 | 512 | 0 | 0 | 7,680 |
| Workload | 253,952 | 4,096 | 16 | 0 | 249,840 |

Session の used に子の使用量を加算しない。実使用量を集計するときは各 Factory の used を足す。delegated まで足すと二重に数える。Workload が上限に達しても Supervisor には 7,680 ページの余裕がある。

K には子の予算に加えて子 Factory 本体の費用が必要になる。親の K 残額を二つの子の上限だけで使い切る配分は成立しない。上の数値は U の計算例であり、セッションの既定値ではない。

## 2. 課金先を選ぶ

Task は生成時に既定 Factory への参照を取得する。既定参照を使うための Factory FD は不要。生成要求の `factory` 欄で課金先を指定する。

| 指定 | 課金先 | 条件 |
|---|---|---|
| `PACHA_NO_FD`（−1） | 呼出 Task の既定 Factory | 既定 Factory が Active |
| 0 以上 | 指定した Factory FD | USE を保持し、対象が Active |
| −2 以下 | 選択不可 | INVALID |

FD 0 は有効な指定なので、既定値には明示的に −1 を入れる。課金先を選べても、対象操作に必要な権限は別に検査される。たとえば別の Factory に Task を作るには、対象 Task の SPAWN と指定 Factory の USE が必要になる。

[ABI 一覧](kernel-structure.md#abi) では F が要求で選んだ Factory、P が対象 Task の既定 Factory、O が既存資源の元の課金先を表す。操作ごとに費用の発生箇所が異なる。

| 場面 | 課金の扱い |
|---|---|
| `task.create`、`task.clone` | F が新 Task の既定 Factory になる。−1 なら親子で予算を共有する |
| `task.replace` | 実行側の既定 Factory は変わらない。準備用 Task も同じ Factory に置く |
| FD の受け渡し | 対象の課金先は変わらない。受取側の FD 表の拡張は受取側の P が負担する |
| 共有メモリの遅延確保 | 仮想上の長さだけでは未実体化ページの U は消費しない。初めて実体化したページは元の所有者に計上する |
| 共有ページの参照 | 同じ実体を別 Task が利用しても U を重ねて計上しない。写像の管理費は別に発生する |
| 私有写像への書き込み | COW で新しく作るページは書込側の既定 Factory に計上する |

たとえば A が実体化した 3 ページを B に渡し、B が私有写像で 1 ページだけ変更すると、A に 3 ページ、B に 1 ページが残る。A の終了後も B が元のページを参照している間は、A の課金先を保持する。

## 3. FD 権限と操作

[入口 1 の操作表](kernel-structure.md#factory-abi) と [共有定義](../../abi/include/pacha/calls.def) に操作番号と引数型を示す。

| 権限 | 用途 |
|---|---|
| USE | 生成要求の課金先に指定する |
| DELEGATE | 予算を分割して子 Factory を作る |
| INSPECT | K/U の内訳を照会する |
| REVOKE | この Factory と子孫の新規利用を遮断する |

### factory.derive

親 FD に DELEGATE が必要。入力の `pacha_derive.limit` は子に割り当てる K/U、`rights` は新しい子 FD の権限を指定する。成功すると呼出元の FD 表に子 FD が入る。

- 親の K に子本体の費用を加え、親の delegated に子の上限を加える。子の K/U をゼロにしても本体の費用は発生する。
- 子 FD の権限は Factory 型で許される範囲で指定する。親自身を USE する権限と、子を発行する DELEGATE は独立している。
- 管理者が子の利用権を維持する場合は USE または DELEGATE を含める。どちらも付けずに作ると、生成時の利用権が直ちに返却され、子は失効処理に進む。照会専用 FD を渡す場合は、利用権を持つ FD から権限を縮小して渡す。
- 予算不足は QUOTA、物理的な確保失敗は NO_MEMORY、失効済みの親からの生成は CLOSED。失敗時に新しい子 FD や委譲額を残さない。

### factory.query

INSPECT が必要。`pacha_budget_info` の limit、used、pending、delegated を返す。失効後も参照を保持していれば照会できる。公開結果に内部状態、利用者数、Task 一覧は含まれない。全額が未使用でも Active と Drained の判別はできない。

### factory.revoke

REVOKE が必要。対象とその子孫をたどり、新規の予約、利用権の取得、子の生成、予約の確定を遮断する。再度の呼出しで同じ資源を二重に返却しない。成功時には対象の枝全体で遮断が完了している。

既存 Task は実行を続けられる。すでに確保したページと FD は残り、後から新しいページを必要とする処理は失敗し得る。成功を受け取った時点でも未処理の予約や外部参照が残る場合がある。

## 4. Factory の寿命

```mermaid
stateDiagram-v2
    [*] --> Active: 生成
    Active --> Closing: 自身か祖先の revoke
    Active --> Closing: 子の最後の利用権を返却
    Closing --> Drained: used と pending がゼロ、子なし
    Drained --> [*]: 利用者も保持参照もゼロ、親へ返却
```

**利用権**には Task の既定参照、USE または DELEGATE 付きの FD、配送中の同等の権限が含まれる。Root を除く Factory は最後の利用権を失うと子孫を含めて失効する。子を使い続ける管理者は、その祖先でも利用権を維持する。

**保持参照**は回収先を存続させる。子から親への参照、課金記録、照会専用 FD も保持参照になる。新規確保の権限を持たない参照が最後まで残ることもある。

Drained の判定には子の一覧が空であることを要求する。上限ゼロの子は delegated に現れなくても、親の管理費と参照を保持するためである。Drained になっても利用者または保持参照が残る間は親に予算を返さない。

子を回収すると、親の一覧から外し、親の used から本体の K を、delegated から子の上限全額を一度だけ引く。最後の子を外した結果、親自身が Drained に進むこともある。Root は停止まで保持する。

## 5. 一件の確保と返却

```mermaid
stateDiagram-v2
    [*] --> Pending: K と U を同時に予約
    Pending --> Charged: 公開時に確定
    Pending --> [*]: 確保失敗または失効後の取消
    Charged --> Held: 回収完了の確認待ち
    Charged --> [*]: 返却
    Held --> [*]: 停止や参照解放を確認して返却
```

1. 予約時に両枠の残額を確認し、課金先を保持して pending に加える。どちらかが足りなければ両方とも変更しない。
2. 実体を確保し、公開直前に課金先の状態を再検査する。確定すると同額を pending から used に移す。
3. 予約後に revoke が先に成立すると、確定は CLOSED で失敗する。内部の予約は Pending に残るため、呼出側は未公開の実体を片付けてから明示的に取り消す。
4. 確定後は資源が実際に再利用可能になった時点で used を減らす。DMA 停止などの確認を待つ Held は used に含める。

課金記録は自分自身の位置を識別に使う。記録を値コピーして二重返却することはできない。公開時の引き渡しには `charge_publish` を使う。同じ所有者に対する確定済みの記録は `charge_merge` で合算でき、used の総額は変わらない。

## 6. 競合と回収の確認

親子関係の変更と失効は親から子の順に扱う。失効の走査には親リンクを使い、委譲の深さに応じてカーネルスタックを消費しない。各 Factory が Closing に変わる時点で、その Factory の新規公開を遮断する。走査が到達する前に子で確定した資源は通常の返却対象として残る。

セッション管理者は終了と予算返却を別々に確認する。

1. [Job の終了](job.md#4-状態と寿命)を待ち、実行主体が残っていないことを確認する。
2. サービス側に残る登録と転送済みの参照を整理する。不要な Factory FD は照会専用のものも含めて閉じる。
3. 親の delegated と管理台帳を照合する。複数の子が同時に増減する場合、合計額だけで特定の子の回収を判定しない。

## 7. 実装と検証

| 参照先 | 確認できる内容 |
|---|---|
| [factory.h](../../kernel/core/factory.h)・[factory.c](../../kernel/core/factory.c) | 内部状態、予算判定、失効、保持参照、課金記録の移動と返却 |
| [entry.c](../../kernel/core/entry.c)・[sys_resources.c](../../kernel/core/sys_resources.c) | 既定 Factory の選択、FD 権限、三つの公開操作 |
| [fd.c](../../kernel/core/fd.c)・[task.c](../../kernel/core/task.c) | 利用権の取得と返却、Task の既定参照 |
| [resources.c](../../kernel/tests/resources.c) | 委譲、予約、失効、子の回収と親への返却の試験 |
| [カーネルの検証記録](../../kernel/tests/README.md) | 実行試験と Frama-C で確認した範囲 |

境界条件には、片方だけの予算不足、上限付近の加算、ゼロ予算の子、予約中の失効、最後の照会 FD の解放、深い枝の回収を含める。どの順序でも上限を超えず、確定と取消が重複せず、最後の返却まで課金先を保持することが検証条件となる。
