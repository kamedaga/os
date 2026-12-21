# Task — アドレス空間と実行イメージ

[Task ABI](kernel-structure.md#task-abi) ・ [Thread](thread.md) ・ [Job](job.md) ・ [FD表](fd.md)

Taskはアドレス空間、FD表、既定Factoryと[所属Job](job.md)への参照、所属Threadを管理する。**生成直後のTaskにはThreadが0本**。スケジューラはThreadを実行単位とする。

```mermaid
stateDiagram-v2
    [*] --> Draft
    Draft --> Live : create または clone でTask FDを公開
    Draft --> [*] : 作成失敗で予約を返却
    Live --> Live : Threadの生成・開始または空間の交換
    Live --> Exiting : 終了要求・最後のThread終了・未使用Taskの回収
    Exiting --> Exited : 全Thread退避と終了結果の確定
    Exited --> [*] : 最後の参照を返却
```

1. `task.create` で空のアドレス空間と指定した初期FDを持つTaskを作る。`task.clone` では対象の空間と継承対象のFDを複製する。どちらもThreadを自動作成しない。
2. `memory.map` で必要な写像を用意し、`thread.create` で開始前のThreadを作る。`thread.start` が成功すると初めてReadyになる。
3. `task.replace` は呼出Threadが所属するTaskの空間を、準備用Taskの空間と交換し、指定した初期文脈で再開する。兄弟Threadの停止を確認し、公開時にCLOEXEC対象を閉じる。Taskの識別、所属Job、既定Factory、他のFDは維持する。公開前の失敗では元の空間とFDを維持し、今回停止したThreadを戻す。
4. 開始前のThreadは最後のSTART付き参照を失うと終了する。thread.createの戻りFDにはSTARTを必須とする。Threadがなく外部参照もないTaskは回収する。実行開始後はTask FDのcloseだけで実行を打ち切らない。終了時に空間とFD表を撤去し、既定Factoryの利用権を返す。転送済みの資源は元の課金先を保持する。
5. Task FDのWAITで終了を待ち、INSPECTで確定した結果を繰り返し参照できる。終了結果はTaskに保持し、FDごとに消費しない。

**起動と交換の確定点**

- createの主対象は生成権を持つTask。初期FD列は呼出元FD、宛先番号、縮小後の権限、属性を指定する。宛先の重複はINVALID。子が自分を操作するためのFDは、新Task自身を指す専用の初期項目で指定できる。自己FDの権限は生成時に許可されたTask権限の範囲に限る。自己参照は外部参照に数えない。
- cloneは自Taskに限る。継承対象は番号と権限を保つ。自己FDは子自身に向け、返信権と継承禁止FDは複製しない。FD表と空間の変更世代を公開前に再検査する。
- startはTaskの終了開始と直列化する。入口の実行許可、スタックの書込許可、ユーザー範囲、CPU集合を再検査し、成功時に一度だけReadyへ移す。失敗時は開始前のまま修正できる。
- replaceの主対象はEXEC付きの自己FD。準備用Taskは同じ所属Jobと既定Factory、Threadなし、空のFD表、別のLiveなTaskに限る。準備用FDにはMAPとCONTROLを要求する。両Taskの変更を止め、初期文脈をstartと同じ規則で検査する。終了と競合した場合は先に確定した操作を優先する。
- 兄弟Threadの退避中は編集権を返す。全員の退避、呼出元の実行権、準備用FDの世代を再検査し、失敗し得る処理を終えてから両Taskの空間を交換する。兄弟の待機と返信を取り消し、CLOEXECと準備用FDの参照を一つずつ返す。確定処理は追加の領域を確保しない。準備用Taskに移した旧空間はCPUの退避と変換撤去を確認して回収する。

Linuxのプロセス、PID、親子関係、孤児の引取り、waitpidでの一度限りの結果回収はLPRとlpr_supervisorが管理する。forkでは複製したTaskに呼出元に対応するThreadを1本作る。execveのELF解析はuserlandが担当する。
