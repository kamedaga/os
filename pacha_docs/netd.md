# netd — Linux のネットワークを Capsule に接続する

[netd](../userland/netd/native/main.c) は一つの PCI ネットワーク装置を預かり、[kobox2](kobox2-design.md) の Linux にドライバ、TCP/IP、ネットワーク名前空間を持たせる。Linux プロセスは [LPR](lpr-supervisor.md) から通常のソケット API を呼ぶ。どのネットワークを使うかは [sessiond](sessiond.md) が起動時に渡す端点で決まる。

```text
Desktop の Supervisor ──────────────────────────┐
                                               │
Capsule A の Supervisor ── netd A ── 専用端点 A ─┤
                                               ├─ netd ── kobox2 Linux ── NIC
Capsule B の Supervisor ── netd B ── 専用端点 B ─┘             ├─ init_net  (lo, eth0)
                                                              ├─ A         (lo)
                                                              └─ B         (lo)
```

## Capsule から選ぶ通信経路

| 指定 | 通信範囲 | 名前解決 |
|---|---|---|
| `--netd=direct` | 要求を受けた sessiond が持つネットワークを共有する | 同じリゾルバーを使う |
| `--netd=sandbox` | 専用の名前空間にループバックを作り、指定された仮想 LAN に接続する | 外部接続 LAN に参加した場合にその LAN の DNS を使う |
| `--netd=none` | ネットワーク端点を渡さない。インターネット、Netlink、パケットソケットの作成は `EAFNOSUPPORT` になる | netd への問い合わせは行わない |

省略時は親の利用端を継承する。Desktop での作成は既定で Desktop と兄弟になり、作成元の sessiond が持つ端点を使う。端点を持たない sessiond に `direct` や `sandbox` を要求すると作成に失敗する。UNIX ドメインソケットは各 Supervisor が扱う。

```sh
capsule create --netd=sandbox red
capsule create --netd=sandbox blue
capsule exec red /bin/busybox ip addr
capsule exec red /bin/capsule run --netd=direct /bin/net-check isolated
capsule exec blue /bin/net-check isolated
capsule run --netd=none /bin/net-check none
capsule destroy red
capsule destroy blue
```

`red` の内側で使う `direct` は `red` のネットワークを共有する。同じ名前空間では TCP の待受ポートや経路表も共有される。独立した名前空間同士では同一ポートをそれぞれ利用できる。`sandbox` は初期状態で外へのルートを持たない。別に渡した IPC や共有ファイルを経由する通信は、この設定の対象外になる。

YAML は `capsule create -c /home/guest/red.yaml` で読み込む。

```yaml
name: red
services:
  netd: sandbox
```

## 権限と名前空間の寿命

[起動構成](../userland/personality/linux/tests/integration/network.toml) で `network = true` を指定できる所有者は一つ。bootstrap が PCI 機能を確保し、storage_boot と root を通して netd に BootFS と装置の FD を渡す。装置を使う Task は [ドライバの起動処理](../userland/netd/native/driver.c) が生成する。起動時の PCI 列挙でネットワーク装置が複数見つかる構成には対応していない。

1. sessiond が作成端から名前空間を要求する。netd は Linux の `unshare_nsproxy_namespaces(CLONE_NEWNET)` で新しい名前空間を作り、管理端を返す。接続の設定を終えた sessiond が別に利用端を受け取る。
2. sessiond は Workload 内の [netd](../userland/netd/native/sandbox.c) に専用端を渡す。Supervisor と子の sessiond に渡すのは、Workload 内の netd の利用端になる。ネスト先も同じ手順で作成できる。
3. [Supervisor](../userland/lpr_supervisor/src/network.c) は要求元スレッドの資格情報を読み取り専用で添付する。LPR が渡せるのはソケットと TUN/TAP の操作、リゾルバー照会で、名前空間を選ぶ番号や資格情報を指定する項目はない。
4. [所有者](../userland/netd/native/service.c) は受信端から名前空間を引き、ソケット識別子をその中で照合する。管理端と利用端の両方が閉じると名前空間の参照を返す。ソケットの寿命は各 FD に付随する通知端の最後の参照まで続く。

各 sandbox の中継 Task は Workload の予算で動く。Linux のソケットバッファと経路表は装置を所有する kobox2 コアのメモリを共有する。名前空間ごとのメモリ上限や帯域制御は設けていない。

<a id="network-authority"></a>
## 仮想 LAN と接続 Capability

一つの LAN に Web、DB、Worker の 3 台を接続すると、どの Capsule からも残りの 2 台へ IP アドレスで通信できる。`localhost` と待受ポート、経路表は独立している。同じアドレスを別の LAN でも使える。

```text
Web (10.42.0.1)     DB (10.42.0.2)     Worker (10.42.0.3)
    eth0                eth0               eth0
     │ veth              │ veth             │ veth
     └───────────────────┼──────────────────┘
                    br0 (development)
```

[Linux 側のリンク管理](../kobox2/linux-sandbox/kobox/boot/net_lan.c) は LAN ごとに専用の名前空間を作り、そこに Linux Bridge を一つ置く。参加するたびに veth ペアを作り、片端を Bridge に接続し、もう片端を Capsule に残す。転送は kobox2 の Linux 内で完結する。既定では閉域 LAN になり、外部への経路も DNS も持たない。

### シェルで接続する

```sh
capsule network create development 10.42.0.0/24
capsule network list
capsule create --lan=development web
capsule create --lan=development --address=10.42.0.2/24 db
capsule create --lan=development worker
capsule inspect web
capsule exec db /bin/busybox ip route
capsule inspect worker
```

`--lan` は `--netd=sandbox` を暗黙に選び、`eth0` を一つ作る。LAN のプレフィックスを省略したときは `10.42.0.0/24` になる。IPv4 のプレフィックス長は 8〜30。アドレスを省略すると netd がネットワーク番号とブロードキャストを除き、空いているアドレスを先頭から割り当てる。指定する場合は LAN のプレフィックスと一致し、同じ LAN で未使用のアドレスが必要になる。

対話用のネットワークイメージには、[TCP と UDP の試験用プログラム](../userland/personality/linux/tests/integration/lan_check.c) がある。3 台とも TCP・UDP の 18763 番で待ち受ける。`probe` は両方のプロトコルで相手が返す 1 文字を検査し、一致すると `LAN UDP and TCP passed` と表示する。

```sh
capsule exec --detach web /bin/lan-check serve 10.42.0.1 W
capsule exec --detach db /bin/lan-check serve 10.42.0.2 D
capsule exec --detach worker /bin/lan-check serve 10.42.0.3 Q

capsule exec web /bin/lan-check probe 10.42.0.2 D
capsule exec web /bin/lan-check probe 10.42.0.3 Q
capsule exec db /bin/lan-check probe 10.42.0.1 W
capsule exec db /bin/lan-check probe 10.42.0.3 Q
capsule exec worker /bin/lan-check probe 10.42.0.1 W
capsule exec worker /bin/lan-check probe 10.42.0.2 D

capsule network destroy development
capsule inspect db
capsule destroy worker
capsule destroy db
capsule destroy web
```

1 台だけを破棄すると、その IP を別の Capsule に割り当てられる。新しい veth は Bridge 側のポートが転送可能になった時点で Gratuitous ARP を送り、ほかの参加者の ARP キャッシュを更新する。[仮想 LAN の統合試験](../userland/personality/linux/tests/integration/lan_test.py) では DB を入れ替え、Web と Worker の両方から同じ IP で新しい相手の応答を確認する。

LAN の破棄で各ポートは `disconnected` になる。プロセスとほかの LAN への接続は継続する。破棄した LAN と同名の LAN を作っても、以前のポートはつながらない。

### インターフェースと経路を指定する

次の例は、作成済みの `development` と `backend` の二つの LAN に参加する。`development` 上の `10.42.0.1` が指定先へのルーターとして動くことを想定している。ここで設定するのは利用側の経路だけで、ルーター側の転送設定は変更しない。

```yaml
name: client
services:
  netd: sandbox
network:
  interfaces:
    eth0:
      connect: development
      address: 10.42.0.10/24
      gateway: 10.42.0.1
      routes:
        172.16.0.0/16: 10.42.0.1
    eth1:
      connect: backend
```

| 項目 | 意味 |
|---|---|
| `interfaces` のキー | Linux から見えるデバイス名。現在の起動要求には最大 8 本を指定できる |
| `connect` | 起動要求を受けた sessiond が持つ LAN の名前 |
| `address` | IPv4 アドレスとプレフィックス。Linux が直結経路を作る |
| `mtu` | NIC の MTU をバイトで指定する。下限は 1280。既定値と上限は WireGuard の LAN で 1420、それ以外は 1500 |
| `gateway` | 同じ LAN 内の既定ゲートウェイ。一つの環境に一つ。CLI では `--gateway` |
| `routes` | 宛先 IPv4 プレフィックスごとに、そのインターフェースから到達できるゲートウェイを指定する |

`direct`、`none`、`capsule exec` で接続は追加できない。`direct` で作った子は共有元の経路を使い、`sandbox` を指定して接続を省略した子は `lo` だけで始まる。複数のインターフェースがある場合、実際にパケットを送る経路は Linux が選ぶ。

<a id="network-topology"></a>

### YAML で複数の LAN と Capsule をまとめて作る

次の `lab.yaml` は Web と DB を閉域 LAN でつなぐ。Web だけがもう一本の NIC から物理回線へ出られる。DB に既定経路はない。

```yaml
networks:
  outside: {subnet: 10.42.0.0/24, internet: true}
  backend: {subnet: 10.65.0.0/24}
capsules:
  web:
    network:
      interfaces:
        wan0: {connect: outside}
        db0: {connect: backend, address: 10.65.0.10/24}
  db:
    network:
      interfaces:
        eth0: {connect: backend, address: 10.65.0.11/24}
```

```sh
capsule network up lab -c /home/guest/lab.yaml
capsule network tree
capsule exec db /bin/busybox ip route
capsule exec web /bin/curl -4fsS https://example.com/
capsule network down lab
```

[CLI](../userland/capsule/topology.c) はファイル全体を読み、次の順で既存の作成操作を呼ぶ。各節のキーが資源名になる。既にある LAN や出口は定義を省き、名前で参照できる。

| 節 | 内容 |
|---|---|
| `uplinks` | `uplink create` と同じ WireGuard、TUN、TAP の設定。物理回線は `physical` として用意されている |
| `networks` | `network create` と同じサブネット、出口、DNS、送信規則、ポート転送 |
| `capsules` | `create` の設定から `name` と `exec` を除いたもの。`parent` が同じファイルにあれば親を先に作る。プログラムは作成後に `capsule exec` で起動する |

一括作成では各 Capsule の netd は既定で `sandbox` になる。接続を省くと `lo` だけで始まる。`network: {provide: private}` は `--provide=private` と同じく、指定した TUN・TAP の提供側を作る。提供側には別の NIC を追加できない。

`network tree` は接続先の [sessiond](../userland/sessiond/src/topology.c) が管理する出口、LAN、接続中の NIC を表示する。Web は両方の LAN に現れる。閉域 LAN は `isolated`、すべての接続を失った構成内の Capsule は `no LAN` に表示される。子の sessiond から親の管理表は見えない。

```text
● physical configured
└── ● outside  10.42.0.0/24  group=lab
    └── ● web  wan0  10.42.0.2  group=lab
● isolated
└── ● backend  10.65.0.0/24  group=lab
    ├── ● db  eth0  10.65.0.11  group=lab
    └── ● web  db0  10.65.0.10  group=lab
```

`group=lab` はその実行で作成した資源を示す。`down` は Capsule、LAN、出口の順に回収し、参照した既存の LAN や出口は残す。個別の破棄もできる。最後の資源が消えると構成名を再利用できる。

作成要求が失敗すると、CLI は同じ実行番号の資源だけを回収する。同名の構成が既にあれば、その構成を残して失敗する。構築中の資源は順次見える。CLI が強制終了して途中の状態が残った場合は、`network tree` で確認し、`network down` で片付ける。

### 閉域 LAN の通信をプロキシに渡す

プロキシを動かす Capsule の内側の NIC に `redirect` を指定する。次は [Tor の試験用 YAML](../userland/personality/linux/tests/integration/tor-lab.yaml) の一部。利用側は `10.73.0.1` を `gateway` と `network.dns` に指定する。

```yaml
lan0:
  connect: inside
  address: 10.73.0.1/24
  redirect:
    tcp: 9040
    'udp:53': 5353
```

[kobox2 の nftables 規則](../kobox2/linux-sandbox/kobox/boot/net_rules.c) は、この NIC で受信した同じサブネット発の IPv4 パケットを、この NIC のアドレスと指定ポートへ転送する。TCP と UDP は NIC ごとに各一規則を指定できる。

- `tcp` はサブネット外宛ての TCP に一致する。同じ LAN の SOCKS ポートへの接続はそのまま届く。
- `udp:53` は宛先ポート 53 の UDP に一致する。プロキシ自身の IP 宛ても対象になる。

プロキシが自分で開始した接続には適用しない。規則は IP 転送を有効にせず、待ち受けるプロセスも起動しない。`network.dns` はその Capsule の `/etc/resolv.conf` に提示する IPv4 アドレスを指定する。別の宛先への通信を禁止するには、経路や出口の送信規則も設定する。

### インターネットに接続する

最上位の sessiond に `--internet` を付けて LAN の作成を依頼すると、netd がその LAN に IPv4 ゲートウェイを一つ接続する。参加する Capsule は個別の名前空間を保ち、LAN の先頭のホストアドレスを既定ゲートウェイとして使う。

```sh
capsule network create outside 10.42.0.0/24 --internet
capsule create --lan=outside shell
capsule exec shell /bin/busybox ip route
capsule exec shell /bin/cat /etc/resolv.conf
capsule exec shell /bin/curl -4 -fsS https://example.com/
capsule exec shell /bin/wget -q -O - http://example.com/
capsule destroy shell
capsule network destroy outside
```

```text
shell 10.42.0.2 ─┐
                  ├─ br0 ─ veth ─ 10.42.0.1 ─ nftables ─ eth0 ─ 上位ネットワーク
build 10.42.0.3 ─┘                └───────── init_net ─────────┘
```

外部接続に使う LAN の範囲は `10.0.0.0/8`、`172.16.0.0/12`、`192.168.0.0/16` のいずれかに収める。同じ出口のサブネットや、その出口を使う別の LAN と重なる範囲は指定できない。出口が異なれば同じ範囲を再利用できる。一つの Capsule には外部接続 LAN を一つと、必要な閉域 LAN を組み合わせられる。

### LAN の出口を選ぶ

`capsule network create` の `--uplink=名前` で、[sessiond が保持する出口の FD](../userland/sessiond/src/uplink.c) を選ぶ。YAML では `uplink: 名前` と書く。`--internet` と `internet: true` はいずれも `physical` を選ぶ省略形。物理回線の出口は DHCP リースからアドレスと DNS を取得する。出口を指定しなければ閉域 LAN になる。

```text
LAN A ─┐
       ├─ ゲートウェイと nftables ─ wg1 ─┐
LAN B ─┘    出口 east の名前空間          │ 暗号化済み UDP
                                         ├─ init_net ─ eth0
LAN C ─── ゲートウェイと nftables ─ wg2 ─┘
            出口 west の名前空間
```

[netd](../userland/netd/native/uplink.c) は出口ごとに経路、NAT、接続追跡を扱う。VPN の名前空間には物理 NIC への既定経路がない。対向先が応答しなくても別の出口に切り替わらない。VPN の DNS を省略したときは LAN に DNS を配布しない。LAN から別の経路に到達できる構成にした場合、その経路にも同じ制限が及ぶわけではない。

`capsule uplink list` の `configured` はローカルのリンクが設定済みであることを示す。対向先とのハンドシェイクや到達性は、実際の通信で確認する。`capsule uplink destroy east` は出口に接続した全 LAN のゲートウェイを撤去する。LAN 内の通信は残り、`capsule network list` に `revoked` と表示される。名前を再利用しても失効した FD は復活しない。再接続には LAN を作り直す。

#### WireGuard

次の例では `east.yaml` に対向先を一つ指定する。アドレスと対向先は IPv4。公開鍵は対向先の `wg pubkey` の出力に置き換える。`keepalive` は秒単位で、省略時は定期送信しない。

```yaml
type: wireguard
address: 10.88.0.2/24
dns: 10.88.0.1
endpoint: 192.0.2.10:51820
peer_public_key: "<対向先の公開鍵>"
private_key_file: /home/guest/east.key
keepalive: 25
```

```sh
capsule uplink create east -c /home/guest/east.yaml
capsule network create work 10.42.0.0/24 --uplink=east
capsule create --lan=work client
capsule exec client /bin/sh
```

[CLI](../userland/capsule/uplink.c) は呼び出した利用者が所有する通常ファイルから `wg genkey` 形式の秘密鍵を読む。モードは `0600` または `0400`。秘密鍵はコマンド引数や一覧に出さず、設定に使った一時領域を消去する。元のファイルは残る。FileD を同じ UID で共有するとほかの Capsule もそのパスを読めるので、鍵の置き場は利用側のマウントから外す。

[kobox2](../kobox2/linux-sandbox/kobox/boot/net_wireguard.c) は物理側に WireGuard デバイスを作り、出口の名前空間に移してから Generic Netlink で鍵と対向先を設定する。外側の UDP ソケットは作成元に残る。対向先の AllowedIPs は `0.0.0.0/0` で、LAN ごとの送信先は下記の規則で絞る。出口の破棄時にはデバイスも削除する。

#### ユーザー空間の VPN

`type: tun` は IP パケット、`type: tap` は Ethernet フレームを渡す。TAP では同じサブネット内の `gateway` を指定する。次の例では OpenVPN を動かす環境と、その VPN だけを使う環境を分ける。

```yaml
type: tap
address: 10.88.0.2/24
gateway: 10.88.0.1
dns: 10.88.0.1
```

```sh
capsule uplink create private -c /home/guest/private.yaml
capsule network create work --uplink=private
capsule create --lan=work client
capsule create --provide=private service
capsule exec --detach service /bin/openvpn --config /home/guest/client.conf
capsule uplink list
capsule exec client /bin/sh
```

`--provide` は提供側に外側のソケットと、その出口の `/dev/net/tun` を使う端点を渡す。提供側は平文を読み書きでき、物理回線にも接続できるので、信頼できる VPN ソフトウェアを置く。物理側のソケットには Linux の特権を渡さない。利用側は LAN の接続だけを受け取る。OpenVPN の実行ファイルと設定は別途用意する。例の TAP なら `dev tap0` を選び、`disable-dco`、`ifconfig-noexec`、`route-noexec` を指定する。アドレスと経路は netd が設定する。

[LPR](../userland/personality/linux/src/network.c) はデバイス番号 10:200 の FD を返す。[kobox2](../kobox2/linux-sandbox/kobox/boot/net_tun.c) は要求元の SELinux ドメインで `tun_socket create` を検査する。利用できるデバイス操作は `TUNSETIFF`、`TUNGETIFF`、`TUNGETFEATURES`、`SIOCGIFHWADDR`。デバイスの種類は出口の設定で決まる。一つの出口を同時に開けるのは一つの open file description に限る。`dup` や `fork` で共有でき、最後の FD が閉じるとデバイスと外部経路が消える。出口は `offline` で残り、提供側の再起動で同じ LAN に再接続できる。

### 送信先と公開ポートを指定する

次の例は HTTPS と特定の SSH サーバーへの通信を許可し、物理 NIC の TCP 8080 番を LAN 内の Web サーバーに転送する。規則は LAN の作成時に指定し、全参加者に適用する。

```yaml
subnet: 10.43.0.0/24
internet: true
allow:
  - tcp:0.0.0.0/0:443
  - tcp:192.168.1.20:22
deny:
  - 169.254.0.0/16
publish:
  - tcp:8080:10.43.0.8:80
```

```sh
capsule network create project -c /home/guest/project.yaml
capsule create --lan=project --address=10.43.0.8/24 web
```

CLI でも `--allow=tcp:192.168.1.20:22`、`--deny=169.254.0.0/16`、`--publish=tcp:8080:10.43.0.8:80` のように指定する。各オプションは繰り返せる。現在の起動要求では許可・拒否・公開を合計 32 件まで指定できる。宛先には IPv4 アドレスか CIDR を使う。プロトコルを省くと全プロトコル、TCP または UDP を指定してポートを省くと全ポートに一致する。

外向きの新規通信は次の順に判定する。

1. `deny` に一致した通信を破棄する。
2. 配布した DNS サーバーへの UDP・TCP 53 番を許可する。既定では出口の DNS に追従する。`dns: 192.168.1.53` で固定し、`dns: none` で配布と DNS 用の許可を止める。CLI では `--dns=IP` または `--dns=none` を使う。ほかの DNS 宛ての通信には通常の送信規則が適用される。
3. `allow` が一件でもあれば、一致する宛先だけを許可する。明示した範囲にはプライベートアドレスも含まれる。
4. `allow` がなければ、プライベートアドレス、共有アドレス空間、ループバック、リンクローカル、`0.0.0.0/8`、マルチキャストとそれ以上の範囲を除いて許可する。

ゲートウェイは別の仮想 LAN や Desktop のローカルソケットへ転送しない。同じ Bridge 内の通信はこのフィルターを通らない。相互の通信も制限したい場合は LAN を分ける。

`publish` は `プロトコル:外側ポート:転送先IPv4:内側ポート` の順に書く。外側ポートは 1024 以上で、同じ出口を使う LAN の間でプロトコルごとに一意にする。転送先を自動割り当てから除くため、受信する Capsule にはその IP を明示する。転送は IP に対して有効で、同じ IP を後から明示的に使う Capsule にも届く。QEMU の user networking ではさらに `console.py --network --login --forward tcp:18080:8080` と指定すると、ホストの `127.0.0.1:18080` からゲストの TCP 8080 番に届く。

[netd のゲートウェイ管理](../userland/netd/native/gateway.c) が範囲とポートを検査し、[kobox2 の nftables 設定](../kobox2/linux-sandbox/kobox/boot/net_rules.c) が LAN ごとのテーブルを一括で確定してからリンクを開く。送信には MASQUERADE、公開ポートには DNAT を使う。リース喪失時は外部接続だけを閉じ、再取得時に設定し直す。ポートを撤去すると該当する IP の conntrack を破棄し、LAN の撤去時はサブネット全体の状態とテーブルを削除する。

### 接続の委譲と寿命

[sessiond の管理範囲](sessiond.md#capsule-control)と LAN の参加者は独立している。たとえば Web のシェルが `development` で通信できても、Web 内の sessiond はその LAN に別の Capsule を追加できない。接続名は要求を受けた [sessiond のローカルな表](../userland/sessiond/src/network.c)で解決する。見つからない名前を上位へ問い合わせることはない。

| 端点 | 保持者 | 操作できる範囲 |
|---|---|---|
| 起動端 | 最上位の sessiond | Desktop の利用端、作成端、出口の FD を取得する |
| 出口の FD | 出口を作った sessiond | その出口を使う LAN の作成、状態の照会、失効、TUN/TAP 提供端の発行 |
| 提供端 | VPN 提供側の netd | 外側の通常ソケットと、指定された一つの TUN/TAP を使う |
| 利用端 | Supervisor、sandbox の netd、sessiond | 一つの名前空間でソケットを操作し DNS を照会する |
| 作成端 | ネットワークを委譲された sessiond | 空の名前空間や独立した LAN を作る |
| 管理端 | 名前空間を作った sessiond | 起動前に接続を組み込み、利用端を一度だけ発行する |
| LAN の接続端 | LAN を作った sessiond | その LAN への参加を予約する。LAN 全体を停止する |
| 接続ごとの FD | 参加を予約した sessiond | 一つのポートの経路設定、状態照会、切断を行う |

[netd の受付処理](../userland/netd/native/service.c) は受信端で許される操作を選ぶ。[接続の処理](../userland/netd/native/lan.c) は次の順に進む。

1. sessiond が接続端でアドレスを予約すると、netd は予約を保持する FD と一度だけ使える票を返す。sessiond は対象の管理端に票を渡す。Linux プロセスは管理端や票を受け取らない。
2. netd は予約と管理端に対応する二つの名前空間を特定し、veth を作る。すべてのポートを用意してからリンクを有効にする。sessiond は経路設定まで成功してから利用端を sandbox の netd に渡す。途中で失敗した場合は準備済みのリンクとアドレスを返す。
3. 接続の FD を閉じると、そのポートを撤去する。管理端を閉じるとその名前空間の接続をまとめて撤去する。LAN の破棄時には、新規予約を止めてからその LAN の予約と接続を取り消す。

外側の sessiond から Web を親に指定して新しい環境を起動すると、外側が持つ LAN を明示的に選べる。同じ操作を Web 内のシェルから依頼すると、Web 内の sessiond が持つ LAN だけが候補になる。物理 NIC の所有は [Device FD](kernel/device.md) で扱う。

### LAN への参加権だけを別の sessiond に渡す場合（未実装）

LAN を作った sessiond が、指定した LAN への参加だけを許す端点を委譲先ごとに発行する。受け取った sessiond は自分の管理する名前空間を追加できる。LAN 全体の停止やほかの委譲先の接続変更はできない。

接続端の最後の参照を閉じると新規の予約ができなくなる。取得済みの予約と成立済みの接続は残る。提供側がその端点を失効させると、複製先を含めてその端点から作られた予約と接続をすべて取り消す。同じ LAN で別の端点から参加した環境は通信を続けられる。

## Linux の認可と非同期 I/O

[Linux 側](../kobox2/linux-sandbox/kobox/boot/net_socket.c) は BootFS に収録したポリシーを読み込み、SELinux の enforcing を確認してから要求を受ける。FileD と同じビルド時点のポリシーを使う。起動後に FileD 側で行ったポリシー更新はネットワーク用コアには伝播しない。

操作ごとに実効 UID・GID とネットワーク用の実効 capability を設定し、SELinux のコンテキストと `sockcreate` をネットワーク用コアで解決する。隔離先では `CAP_NET_ADMIN` を外す。raw ソケットには `CAP_NET_RAW` が必要になる。ログイン構成の `auth_t` には TCP ソケットの作成を許可していない。

[LPR](../userland/personality/linux/src/network.c) の `AF_INET`、`AF_INET6`、`AF_PACKET`、`AF_NETLINK` は Linux の非ブロッキングソケットにつながる。Netlink は Route と Generic を扱う。送受信窓は本文 64 KiB、補助データ 1 KiB。複数の iovec を一つにまとめ、ストリームでは部分成功を返す。Linux 内部の FD やポインタを参照するフィルターの取り付け、パケットリングの共有は扱わない。

Linux の待ち行列で変化を記録し、netd は変化したソケットにだけ通知する。LPR は通知を消費してから Linux に現在の状態を問い合わせる。ブロッキング操作、poll、select、epoll が待つのはこの通知端で、待機中も netd は他の要求を処理できる。

## リンクとアドレス

[DHCP クライアント](../userland/netd/native/lease.c) は Route Netlink のリンク通知を受け取り、キャリアが上がると DHCPv4 を開始する。取得した IPv4 アドレス、マスク、既定経路を Linux に設定する。LPR は `/etc/resolv.conf` を開くときに現在の DNS サーバーを問い合わせる。リンク切断時は割り当てを解除し、再接続時に取り直す。

有線の試験では virtio-net を使う。無線用のパッケージは Intel AX210 のドライバとファームウェアを収録し、利用者空間の wpa_supplicant が nl80211 を使って接続する。通常のシェルには無線設定用の権限を追加しない。[仮想無線機の試験](../userland/personality/linux/tests/integration/wifi_test.py) は専用イメージの hostapd と wpa_supplicant にだけ管理権限を与える。

## 起動と試験

[Linux ログイン環境](build.md#linux-login) に加え、ホストの curl、GNU wget、OpenSSH クライアント、CA 証明書を使う。実行例はリポジトリ直下から開始する。

```sh
JOBS=8 bash pack/scripts/build_network_package.sh
tests=userland/personality/linux/tests/integration
python3 -B "$tests/console.py" --network --login
```

作成済みのイメージは `--reuse` で起動する。ビルドだけ行う場合は `--build-only` を付ける。[通信試験](../userland/personality/linux/tests/integration/network_test.py) は `--network --login` のイメージを使う。ホストに `/usr/sbin/sshd` と `ssh-keygen` が必要で、DNS 試験は `example.com` を問い合わせる。HTTP と SSH はループバックに一時サーバーを立てる。ゲスト鍵は試験用のディスクコピーにだけ書き、SSH はホスト鍵を検証した後に固定コマンドを実行する。

[仮想 LAN の試験](../userland/personality/linux/tests/integration/lan_test.py) も同じログインイメージを使う。別々の LAN に同一アドレス・同一ポートで応答するサーバーを置き、TCP と UDP で相手を識別する。複数リンクの作成に失敗したときの回収と、LAN を破棄した後に残る経路も検査する。

```sh
python3 -B "$tests/network_test.py"
python3 -B "$tests/lan_test.py"
python3 -B "$tests/uplink_test.py"
```

[外部接続の試験](../userland/personality/linux/tests/integration/uplink_test.py) は同一ホストの別ポートへの通信制限、SSH の公開鍵認証、TCP・UDP の転送先の切替も確認する。`--public` を付けると Capsule 内から `example.com` へ HTTPS と HTTP で接続し、応答の本文を検査する。

ログイン用のイメージを作成済みなら、手元の WireGuard 設定で対話シェルを起動できる。次のコマンドはホスト側で実行する。

```sh
python3 -B "$tests/console.py" --wireguard /path/to/profile.conf
```

[対話試験用の起動処理](../userland/personality/linux/tests/integration/wireguard_console.py) は、対向先が一つで IPv4 のアドレス、DNS、接続先と `AllowedIPs = 0.0.0.0/0` を持つ設定を読み込む。`::/0` を併記した場合も利用するのは IPv4 のみ。追加のフックや事前共有鍵を含む設定は受け付けない。一時ディスクはホストの `/dev/shm` に作り、通常終了時に削除する。

ログイン後、最初に `vpn` を実行すると出口と LAN を作り、ゲストのホームに置いた鍵と設定ファイルを削除してから専用シェルを開く。初回の `vpn` 実行まではゲストの同じ UID から鍵を読める。`vpn-ip` は Cloudflare の HTTPS エンドポイントに問い合わせ、接続元の IPv4 アドレスと国コードを表示する。`exit` で Desktop に戻り、再度 `vpn` で同じ LAN に参加できる。これら二つのコマンドは `--wireguard` で起動した試験環境だけに入る。

[WireGuard の試験](../userland/personality/linux/tests/integration/vpn_test.py) は独立した二つの Linux 名前空間に対向先を置く。通常回線と二つの VPN が同じ IP・ポートで別の本文を返すため、出口の混線や切断後の迂回を検出できる。[OpenVPN の試験](../userland/personality/linux/tests/integration/openvpn_test.py) は一時ディスクに Linux ELF を追加し、TUN と TAP の両方で TLS 接続と HTTP 通信を確認する。ホストには非特権の `unshare -Urn`、WireGuard、`/dev/net/tun`、iproute2、OpenSSL が必要。Ubuntu 24.04 では次のようにツールを展開できる。

```sh
mkdir -p .artifacts/vpn-test
(
    cd .artifacts/vpn-test
    apt-get download wireguard-tools openvpn liblzo2-2 libpkcs11-helper1t64 libnl-genl-3-200
    for package in ./*.deb; do dpkg-deb -x "$package" .; done
)
python3 -B "$tests/vpn_test.py"
python3 -B "$tests/openvpn_test.py"
```

[一括構築の試験](../userland/personality/linux/tests/integration/topology_test.py) は既存 LAN の再利用、複数 NIC、親子の作成順、子からの操作拒否、途中失敗時の回収を検査する。[Tor の試験](../userland/personality/linux/tests/integration/tor_test.py) では上の WireGuard 用ツールに加えて Tor と libevent を使う。

```sh
mkdir -p .artifacts/tor-test
(
    cd .artifacts/tor-test
    apt-get download tor libevent-2.1-7t64
    for package in ./*.deb; do dpkg-deb -x "$package" .; done
)
python3 -B "$tests/topology_test.py"
python3 -B "$tests/tor_test.py"
```

Tor クライアントはゲストの `router` で動く。ホストでは外部への経路がない名前空間にディレクトリ当局一つ、リレー五つ、DNS と HTTP の試験サーバーを起動する。公開 Tor 網には接続しない。

```text
socks ─────── SOCKS ──────┐
                          ├─ router の Tor ─ WireGuard ─ Tor 試験網 ─ HTTP / DNS
transparent ─ TCP / DNS ──┘
```

WireGuard 側の LAN はリレーの IP だけを許可する。HTTP への直通が失敗し、Tor の起動後に両方の Capsule から本文が取得でき、出口側の DNS に問い合わせが届くことを検査する。最後に WireGuard の出口を破棄し、両方の通信が止まることを確認する。

### 公開 Tor 網と WireGuard の同時試験

[公開網の試験](../userland/personality/linux/tests/integration/public_tor_test.py) は手元の WireGuard 設定を使う。同じ鍵を使っている別の VPN セッションは先に終了しておく。試験用イメージは `--network --login --build-only` で作成し、Tor と libevent は上記の手順で展開する。

```sh
python3 -Bu "$tests/public_tor_test.py" /path/to/profile.conf
```

[試験用 YAML](../userland/personality/linux/tests/integration/public-tor.yaml) は二つの Tor クライアントと四つの利用環境を作る。二つのクライアントはデータディレクトリを分け、内側の LAN のみで TCP と DNS を待ち受ける。WireGuard の LAN に接続する NIC だけに `mtu: 1280` を指定している。

```text
normal  ─────────────────────────────── physical
vpn     ─────────────────────────────── tunnel
tor     ── clear-lan ── gateway-direct ── physical
tor-vpn ── vpn-lan ──── gateway-vpn ───── tunnel
```

四つの curl が準備できたところで一斉に開始し、`check.torproject.org/api/ip` が返す IPv4 アドレスと Tor 判定を表示する。通常回線の公開 IP も判定先に伝わる。二つの Tor 回路が同じ出口を選ぶ場合もある。

Tor 利用側では IPv6 の既定経路がないことを確認し、両方から `www.torproject.org` を名前解決する。試験用 NIC の各フレームの先頭 128 バイトを記録し、通常回線で問い合わせた判定先の DNS 名があり、Tor 側だけで問い合わせた DNS 名がないことを検査する。記録と秘密鍵を含む試験ディスクは `/dev/shm` に置き、終了時に削除する。

最後に `gateway-direct` を停止し、続いて WireGuard の出口を破棄する。切断の確認では判定先の IP を curl に直接渡し、名前解決の失敗と区別する。通常回線からは同じ宛先に引き続き接続できることを確認する。

仮想無線の試験には Ubuntu 24.04 の hostapd と libnl を使う。ホストにインストールせず、作業ディレクトリに展開できる。次の手順では仮想無線機 2 台を使い、WPA2-PSK の接続とデータフレームの受信を確認する。実機の電波、割り込み、ファームウェアの動作はこの試験では確認できない。

```sh
JOBS=8 bash pack/scripts/build_network_package.sh --hwsim
JOBS=8 bash pack/scripts/build_wifi_package.sh
python3 pack/scripts/build_wifi_supplicant.py
mkdir -p .artifacts/wifi-test
(
  cd .artifacts/wifi-test
  apt-get download hostapd libnl-3-200 libnl-genl-3-200 libnl-route-3-200
  for package in *.deb; do dpkg-deb -x "$package" .; done
)
python3 -B "$tests/console.py" --hwsim --build-only
python3 -B "$tests/wifi_test.py"
```
