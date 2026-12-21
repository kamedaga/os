# Mesa VirGL の render-target / sampler-view 資源再利用

## 対象と変更内容

対象は Mesa 25.1.9。正式に管理する差分は
[0001-virgl-cache-render-target-sampler-view.patch](../patches/mesa/0001-virgl-cache-render-target-sampler-view.patch)
の1ファイル・1行追加のみである。

`src/gallium/winsys/virgl/drm/virgl_drm_winsys.c` の `can_cache_resource()` に、
次の条件を追加する。

```c
bind == (VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW)
```

描画先にもサンプリング元にも使う資源を、既存の再利用キャッシュの対象にする。
完全一致の条件であり、任意の追加フラグを許可するビット判定ではない。
`SAMPLER_VIEW` 単独も新たには許可しない。

サイズ・format・sample count などの互換性判定、busy 判定、external 資源を
キャッシュへ戻さない処理は変更しない。解放時に毎回破棄する代わりに、
条件の合う再利用可能な資源を既存キャッシュから取得する。
新しいキャッシュ機構、submit のまとめ処理、完了確認の共有は追加しない。

## 副作用と検証範囲

- 既存キャッシュの期限は1秒だが、回収は次のキャッシュ操作時に行われる。
  タイマーによって必ず1秒後に解放される仕組みではなく、容量上限もこの変更では追加しない。

再利用によってリソースの保持期間が延びる。ID 数の増減だけから物理 GPU メモリの使用量は判断できない。変更を評価する際は、描画結果、再利用時の同期、メモリ圧迫下の回収、複数クライアントでの FD 共有をそれぞれ確認する。
