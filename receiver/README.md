# receiver ― ST 2110 受信部（ステップ1a〜1e）

映像 4 系統（ST 2110-20、系統 1〜4）と音声 1 系統（ST 2110-30）を、ST 2022-7 の A 系／B 系で受信する単体プロセス `mv-receiver` です。MTL のパイプライン API（`st20p`／`st30p`）を直接使います（要件定義書 付録B）。

- **ステップ1a**: 受信の中核（SDP の解釈、受信、ST 2022-7、受信状態、統計）
- **ステップ1b**: 4 系統化、**合成部への受け渡し（共有メモリ）**、**状態と統計の公開（JSON）**、検証用の受け側 `mv-ipc-consumer`
- **ステップ1c**: **MTL のスケジューラの分割**（`data-quota-mbs-per-sch`）、lcore の明示、どのスケジューラにどの系統が載りどの CPU で動くかのログ（付録B「早期に決めるべき事項」7）
- **ステップ1d**: 合成部への試験入力 `shm-feeder`（検証専用。受信部の代わりに共有メモリへ 59.94Hz で書く）。受信部（`src/`）は変更なし
- **ステップ1e**: 要件定義書 v6.1 への対応。受け付ける映像を **1080/59.94i と 1080/59.94p の 2 つ**に限り、**同じ素材の重複**と **59.94p の 3 系統目**を拒否する。拒否したときは、それまでの受信を続ける

合成・エンコード（ステップ2）、NMOS（ステップ4）、REST API・WebGUI・設定ストア（ステップ4・5）、systemd ユニット（ステップ7）は後続のステップで実装します。

## ファイル

| パス | 内容 |
|---|---|
| `src/mv_sdp.[ch]` | SDP の解釈と受理判定（libc のみ。MTL 不要） |
| `src/mv_admit.[ch]` | **操作の受け付けの判定**（SDP の受理、素材の重複、59.94p の本数、拒否したときの扱い。libc のみ。MTL 不要） |
| `src/mv_rx.[ch]` | 受信の中核（MTL の初期化、系統ごとの st20p、st30p、受信状態、統計、状態 JSON） |
| `src/mv_ipc.[ch]` | **受信部 → 合成部の共有メモリ**（配置の取り決め、書き手・読み手の関数。libc のみ） |
| `src/mv_netvsc_guard.[ch]` | Hyper-V 上で MTL を初期化する前の安全確認（付録F-4） |
| `src/mv_sch_info.[ch]` | MTL のスケジューラのスレッド（`mtl_sch_N`）の「動いてよい CPU」「最後に動いた CPU」を `/proc/self/task` から読む。CPU の一覧（`1,3-5`）の解釈と表示（ステップ1c） |
| `src/main.c` | `mv-receiver`（設定の読み込み、系統ごとの SDP の検証、観察用のコールバック） |
| `tools/mv-sdp-check.c` | `mv-sdp-check`（SDP の解釈と受理判定だけを行う。MTL 不要） |
| `tools/mv-ipc-consumer.c` | `mv-ipc-consumer`（共有メモリを合成部と同じ読み方で読む検証用の受け側。MTL 不要） |
| `tests/test_sdp.c` | SDP の単体試験（MTL 不要） |
| `tests/test_admit.c` | 操作の受け付けの単体試験（重複、本数、拒否したときの扱い、起動時の順番。MTL 不要） |
| `tests/test_ipc.c` | 共有メモリの単体試験（seqlock、epoch、状態、2 スレッドでの読み書き。MTL 不要） |
| `tests/shm-feeder.c` | `shm-feeder`（合成部への試験入力。検証専用で、製品・systemd のユニットには含めない。MTL 不要。ステップ1d） |
| `tests/run-shm-feeder-test.sh` | `shm-feeder` の単体試験（`mv-ipc-consumer` で読んで確かめる） |
| `tests/samples/` | 試験用 SDP。一覧は同ディレクトリの README |

## ビルド

```bash
make -C receiver test                    # SDP、操作の受け付け、共有メモリの単体試験（MTL 不要）
make -C receiver sdp-check consumer      # mv-sdp-check、mv-ipc-consumer（MTL 不要）
make -C receiver feeder                  # shm-feeder（検証専用。MTL 不要）
make -C receiver receiver \
     PKG_CONFIG_PATH=... RPATH_FLAGS=... # mv-receiver（pkg-config mtl を使う）
```

VM での検証では `setup/mtl-loopback/run-receiver-1b-loopback.sh` が `/opt/multiviewer-verify/receiver-1b/` にビルドします（手順は [SETUP.md](../SETUP.md) の「ステップ1b」「ステップ1e」）。

## 起動

```bash
sudo mv-receiver \
     --video1-sdp cam1.sdp --video2-sdp cam2.sdp --video3-sdp cam3.sdp --video4-sdp cam4.sdp \
     --audio-sdp audio.sdp \
     --port-a native_af_xdp:enp1s0f0 --port-b native_af_xdp:enp1s0f1 \
     --status-json /run/multiviewer/receiver-status.json \
     --stats-interval 5 --stats-json stats.jsonl --summary summary.txt
```

- **系統番号 1〜4 は固定です**（`FR-VID-06`）。`--videoN-sdp` の N が、ログ・統計・状態 JSON・共有メモリの名前（`<prefix>-videoN`）・観察用の CSV のすべてで同じ系統を指します。`--video-sdp` は `--video1-sdp` と同じです（1a との互換）
- **系統ごとに独立しています。** SDP が無い系統は「未設定」、読めない・対応範囲外の系統は「SDP 拒否」、受信セッションを作れなかった系統は「受信開始の失敗」として、残りの系統で受信を始めます（`FR-VID-03`、`FR-PTP-07` と同じ方針）。**SDP の拒否には、素材の重複と 59.94p の本数超過を含みます**（次の節）。どれも理由をログ・状態 JSON・共有メモリに残します
- **系統ごとに有効／無効を切り替えられます**（`--videoN-enabled off`、`--audio-enabled off`。実行中の切り替えは `mv_rx_set_enabled()`。ステップ4 で NMOS の activate／deactivate をつなぐ先）。**無効にした系統の、画面上の表示名は「Leave」です**。検証用に `--disable-at CH:SEC`／`--enable-at CH:SEC` があります
- **素材は実行中に切り替えられます**（`mv_rx_set_source()`。ステップ4・5 で NMOS、REST API、WebGUI をつなぐ先。外部から切り替える接続口はまだありません）。検証用に `--switch-at CH:SEC:FILE` があります（受信開始から SEC 秒で、系統 CH の素材を FILE の SDP に切り替える。Leave の系統なら有効にする）。`--disable-at`・`--enable-at`・`--switch-at` は合わせて 16 件までです
- **A 系／B 系は SDP の `a=group:DUP` で決めます**（`FR-VID-07`③）。A 系と B 系のフォーマットが異なる SDP は拒否します（`FR-VID-09`）
- **SSM の Join は系統ごとに、その系統の `a=source-filter` の source IP で行います**（付録F-3 の 7）
- **バックエンドはポート名で切り替えます**（`CON-HW-04`）。`kernel:<if>` は kernel socket（VM の検証用）、`native_af_xdp:<if>` は AF_XDP（本番）、PCI アドレスは DPDK です。MTL の受信キューは、ポートごとに 5 本（映像 4＋音声 1）を確保します
- `--check-sdp` は SDP を解釈・検証した結果だけを出して終了します（MTL を初期化しません）。`--preflight` は安全確認までで終了します

設定はコマンドラインの代わりに設定ファイルでも与えられます（キーはオプション名から `--` を除いたもの。コマンドラインが優先）。

```ini
# receiver.conf
video1-sdp = /path/to/cam1.sdp
video2-sdp = /path/to/cam2.sdp
video3-enabled = off
audio-sdp = /path/to/audio.sdp
port-a = native_af_xdp:enp1s0f0
port-b = native_af_xdp:enp1s0f1
status-json = /run/multiviewer/receiver-status.json
```

オプションの一覧は `mv-receiver --help` で表示します。終了コードは 0＝設定した系統がすべて受信を開始できた、1＝引数・設定の誤り等、2＝拒否した SDP がある（他の系統は受信した）、3＝安全確認で中止・MTL の初期化に失敗・受信を開始できなかった系統がある です。

## 素材の設定と、拒否したときの動作（ステップ1e）

素材の設定（`mv_rx_set_source()`）と、有効に戻す操作（`mv_rx_set_enabled()`）は、**受信を止める前に**同じ判定（[src/mv_admit.h](src/mv_admit.h)）を通します。

| 判定（上から順） | 拒否する条件 | 状態 JSON の `kind` |
|---|---|---|
| SDP | 対応範囲外（1080/59.94i と 1080/59.94p 以外、10bit 4:2:2 でない等）、読めない | `sdp` |
| ポート | 使える系（A／B）が無い | `legs` |
| 重複（`FR-SRC-16`） | 受信中の他の系統と、**A 系どうしまたは B 系どうし**でマルチキャストアドレスとポート番号が一致する。送信元 IP の違いは問わない | `duplicate` |
| 59.94p の本数（`FR-SRC-17`） | 他に 1080/59.94p を受信中の系統が、すでに 2 つある | `limit_1080p5994` |

- **「受信中」は、受信セッションを持つ系統です**（`config_state` が `active`）。信号が来ているかどうかは問いません。Leave・未設定・拒否・失敗の系統は数えません
- 自分自身とは比べません。受信中の系統の 59.94p を別の 59.94p に替える操作は、合計が増えないので通ります
- 上限の 2 は `mv_admit.h` の `MV_ADMIT_MAX_1080P5994` の 1 か所で定めます

拒否したときの動作は、理由の種類によらず、その系統の状態で決まります。

| 系統の状態 | 拒否したあと |
|---|---|
| 受信中 | **それまでの受信を続ける。** セッションに触れない。素材の割り当ても変えない |
| 無効（Leave） | **Leave のまま、元の割り当ても変えない** |
| 起動時、未設定、拒否、失敗 | 「SDP 拒否」にして、理由を残す。起動時は系統1 から順に判定するので、重複や 3 本目の 59.94p は番号の大きい系統が拒否される。使える系が無い場合だけは、従来どおり「受信開始の失敗」 |

どの場合も、理由と時刻をログと状態 JSON の `last_rejection` に残します。無効にする操作は、いつでも通ります。無効のまま割り当てだけを変える場合は、重複と本数を判定せず、有効に戻すときに判定します。

`mv_rx_set_source()`・`mv_rx_set_enabled()` は、**拒否（`MV_RX_REJECTED`）とセッションの作成の失敗（`MV_RX_FAILED`）を区別して**返し、理由の文字列も渡します。判定を通ったあとの作成の失敗は「受信開始の失敗」になり、前の素材には戻りません。

受信中の切り替えでは、指示から最初の 1 枚まで（`first_ms`）と、欠けのない最初の 1 枚まで（`complete_ms`）の時間を測り、ログと summary に出します（目標は 1 秒以内。`FR-SRC-18`）。

## MTL のスケジューラ（ステップ1c）

MTL は受信セッションを「スケジューラ」に載せます。スケジューラ 1 つは 1 本のスレッド（`mtl_sch_N`）で、lcore（1 つの CPU）に固定され、**ビジーポーリングでその CPU を占有します**。MTL はセッションごとに帯域枠を数え、スケジューラの帯域枠の上限を超えるまで同じスケジューラに載せます（先頭から順に、入るところへ）。

| 設定（コマンドライン／設定ファイル） | 既定 | 内容 |
|---|---|---|
| `--data-quota-mbs-per-sch MBPS`／`data-quota-mbs-per-sch = MBPS`（`data_quota_mbs_per_sch` も可） | 0（MTL の既定） | スケジューラ 1 つあたりの帯域枠。**0 なら MTL の既定のまま（既定の動作は 1b と同じ）**。MTL の既定は 1080p59.94 10bit の帯域 × 12 ＝ 31,068 Mbps で、映像 4 系統と音声は 1 つのスケジューラに載る |
| `--lcores LIST`／`lcores = LIST` | 空（MTL に任せる） | MTL に渡す lcore（例 `1-2`）。MTL は EAL に `-l 0,<LIST>` と `--remap-lcore-ids` を渡す。CPU 0 は DPDK の main lcore で、スケジューラは LIST の CPU を小さい順に使う。**LIST に 0 を含めないこと** |

MTL が受信の映像 1 系統に数える枠は、フォーマットとポート数で決まります（`st20_get_bandwidth_bps` × ポート数。10bit）。音声の枠は「帯域枠 ÷ 1000」です。

| フォーマット | 1 ポート | 2 ポート（ST 2022-7） |
|---|---|---|
| 1080/59.94i | 1,294 Mbps | 2,588 Mbps |
| 1080/59.94p | 2,589 Mbps | 5,178 Mbps |

帯域枠を指定しない場合、MTL は映像の枠を 12/8 倍して数えます。それでも、最大の組み合わせ（59.94p 2 系統＋59.94i 2 系統、2 ポート）の合計は、音声を含めて 23,329 Mbps で、上限の 31,068 Mbps に収まり、スケジューラは 1 つです。

帯域枠の目安（59.94i だけの 4 系統）:

| 分け方 | 1 ポート（kernel socket、VM の検証） | 2 ポート（ST 2022-7、本番） |
|---|---|---|
| 1 つのスケジューラに 2 系統（スケジューラ 2 個） | `2600` | `5200` |
| 1 つのスケジューラに 1 系統（スケジューラ 4 個） | `1300` | `2600` |

59.94p が混ざる場合（音声を含む。系統1〜4 の順に並べて書く。p＝59.94p、i＝59.94i）:

| 帯域枠（1 ポート） | 帯域枠（2 ポート） | p 2 系統＋i 2 系統 | p 1 系統＋i 3 系統 |
|---|---|---|---|
| `2600` | `5200` | 3 個（p、p、i＋i）。並びによらない | 3 個（p、i＋i、i） |
| `3900` | `7800` | **並びで変わる**（下記） | 2 個 |
| `5200` | `10400` | 2 個。並びによらない | 2 個 |

- **同じ構成でも、並びでスケジューラの数が変わることがあります。** MTL は系統1 から順に、入る最初のスケジューラへ載せるためです。帯域枠 `3900`（1 ポート）の例:
  - p、p、i、i の順 → **2 個**（系統1＋系統3 ＝ 3,883、系統2＋系統4 ＝ 3,883）
  - i、i、p、p の順 → **3 個**（系統1＋系統2 ＝ 2,588 で、残りに p の 2,589 が入らない。系統3 と系統4 は 1 つずつ）
- 並びによらない `2600`・`5200`（2 ポートなら `5200`・`10400`）を選び、**lcore は最も多くなる場合の数だけ用意してください**
- **受信中の切り替えでも、必要な数が変わります。** たとえば帯域枠 `2600`（1 ポート）では、59.94i 4 系統は 2 個ですが、1 系統を 59.94p に替えると 3 個になります。lcore が足りないとセッションの作成に失敗し、その系統は「受信開始の失敗」になります（前の素材には戻りません）

この表の値は、MTL v26.09 のソースの計算式と割り当ての手順で計算したものです。59.94p を含む構成の実測は、まだありません。

- スケジューラの数だけ lcore（CPU）が要ります。`--lcores` を指定するなら、スケジューラの数以上の CPU を並べてください（足りないとセッションの作成に失敗します）
- 4 系統を 3 つのスケジューラに均等に分けることはできません（同じ帯域の系統が先頭から詰められるため）
- **送信（MTL の `st20_tx_create`）では 1080i の 1 系統を 647 Mbps と数えます**（高さを半分にしてから `st20_get_bandwidth_bps` を呼び、関数の中でもう一度半分になる。受信の半分）。送信の音声は「帯域枠 ÷ 300」です。検証用の送信プログラムで 4 系統を 2 つに分けるには 1300 を指定します（2600 では 1 つに収まる。ステップ1c の送信が 1 本だった原因。[SETUP.md](../SETUP.md) の「ステップ1d」）。MTL の上流の食い違いで、送信が外部の機器である本番の受信部には関係しません
- **`--lcores` は、その計算機で lcore を使う MTL のプロセスが受信部だけのときに指定してください。** MTL はプロセス間の lcore の使用中を、DPDK が振り直した lcore の番号で共有メモリに記録します。2 つのプロセスがそれぞれ lcore を指定すると、番号が同じでも CPU が違う（または逆）ことが起き、正しく避けられません。VM の検証では、送信プログラムを `--cpus`（lcore を使わずスレッドで動かす）にしています
- **CPU に固定されるのは MTL のスケジューラのスレッドだけです。** DPDK の `rte_eal_init` は呼んだスレッドを main lcore に固定しますが、MTL はそれを別スレッドで呼んで待つため（`lib/src/dev/mt_dev.c` の `dev_eal_init_thread`）、受信部の main スレッドと、その後に作る映像・音声の受信スレッド（共有メモリへの書き込み）・監視は、起動時の CPU の範囲（既定はすべての CPU）で動きます。スケジューラの CPU に載ることもありえます（ログの「CPU: mtl_init の後の受信部の main スレッド」と summary の `mtl.affinity_after_init`）。本番での CPU の割り振りはステップ2で決めます

ログ（標準出力）に次を出します。

- 起動時: 帯域枠（指定か既定か）、lcore の指定、`mtl_init` の前後の CPU
- 系統ごと: `映像 系統N: MTL のスケジューラ sch K に載った（この系統の帯域枠 …）`。音声は番号を返す API が無いため、MTL のログの `st30_rx_create(sch,session), succ on …` を見ます
- 受信開始の約 1 秒後（と、系統の有効化のたびに）: `MTL のスケジューラの配置: N 個（使用中の lcore M 個）、スレッド n 本` と、スケジューラごとに `sch K: スレッド mtl_sch_K（tid T）動いてよい CPU c、最後に動いた CPU c'。映像 系統1、映像 系統2`
- MTL 自身のログ（info 以上）: `sch_request(N)`、`st20_rx_create_with_mask, succ on sch N session M`、`sch_start(N), succ on lcore L`、10 秒ごとの `SCH(N:sch_N): … avg loop X ns` と `RX_VIDEO_SESSION(N,M): … cpu busy X`

**スケジューラのスレッドの CPU 使用率は、負荷にかかわらず 100% 前後に見えます**（ビジーポーリング。1b の 1 系統でも 101.5%）。追いついているかは、MTL の `cpu busy`（スケジューラの 1 周の平均時間 ÷（パケット間隔 × 3）× 100。MTL は 95 を超えると「忙しい」とみなす）、カーネルのソケットが捨てたパケット（`/proc/net/udp` の drops、`/proc/net/snmp` の `RcvbufErrors`。kernel socket の場合）、欠けたフィールドで判断します。

summary（`--summary`）に `mtl.data_quota_mbs_per_sch`、`mtl.quota_limit_mbs`、`mtl.lcores`、`mtl.affinity_before_init`、`mtl.affinity_after_init`、`mtl.sch_cnt`、`mtl.lcore_cnt`、`mtl.sch_threads`、`mtl.schK.tid`／`cpus_allowed`／`last_cpu`、`videoN.mtl.sch`、`videoN.mtl.quota_mbs`、`audio.mtl.quota_mbs` を出します。

スケジューラの分割は MTL 内部の割り当てだけを変えます。**合成部への受け渡し（付録B-2、共有メモリの配置）は変わりません。**

## 合成部への受け渡し（共有メモリ）

取り決めの本体は [src/mv_ipc.h](src/mv_ipc.h) です（配置は `_Static_assert` で固定）。合成部（ステップ2）は `mv_ipc.c` をそのまま使うか、同じ配置を読みます。

### 方式と、その理由

| 決めたこと | 理由 |
|---|---|
| **POSIX 共有メモリ**（`/dev/shm/<prefix>-video1`〜`4`、`<prefix>-audio`。prefix の既定は `multiviewer`） | 受信部と合成部を別プロセスにしたまま（受信部は MTL と hugepages を持つ。合成部の不具合で受信を止めない）、画素を複写せずに渡せる。1 フィールド 2,592,000 バイト × 59.94 × 4 系統 ≒ 621MB/s を、ソケットやパイプで送ると複写が 2 回増える |
| **受信部は起動時に 5 つすべてを作る**（未設定・無効の系統も） | 合成部は系統の状態（未設定／無効／SDP 拒否／受信開始の失敗／有効）もここから読み、`FR-CMP-11` のタイル表示を決められる。系統番号は名前で固定（`FR-VID-06`） |
| **プル型**: 合成部は自分の 59.94Hz の時計で、その時点の最新を取りにいく（`latest_seq`） | `FR-CMP-11`（到着に駆動されない）、付録B。受信部は合成部を待たない。合成部が遅れても受信は止まらない |
| **系統ごとに 4 スロットのリング**、容量は受理しうる最大の 1 枚（1080p 4:2:2 10bit＝5,184,000 バイト）で固定 | 書き手が書いている 1 枚、読み手が読んでいる 1 枚、最新の 1 枚に余裕 1 枚。リングが短いほど古い絵が残らない（低遅延、最小バッファ）。SDP が変わってもオブジェクトを作り直さない |
| **ロックを持たない seqlock**。書き手は系統ごとに 1 スレッドだけ。読み手は共有メモリに一切書かない（`O_RDONLY`／`PROT_READ`） | 合成部が止まっても落ちても、受信部は待たされない・壊されない。読み手の数に制限がない（検証用の受け側と合成部を同時に動かせる） |
| **受信部での複写は 1 回**（MTL のフレーム → スロット）。読み手はスロットを直接読む | MTL のフレームは `put_frame` で返す必要があり、合成部の都合で MTL のバッファを持ち続けられないため。複写の時間は統計に出す（`ipc.copy_ms_avg／max`） |
| **時刻は `CLOCK_MONOTONIC`**（`arrival_mono_ns`） | 同じホストの別プロセスで直接比べられる。合成部は自分の時計と比べて「最後の到着からの経過」を求め、**200ms（`FR-CMP-12`）を超えたらタイルを黒＋「信号なし」にする**。PTP の時刻ではないので、PTP が未ロックでも成り立つ（`FR-PTP-07`） |
| **受信状態（`sig`、`FR-GUI-11`、約 1 秒）は別の値として置く** | ダッシュボード用の判定でヒステリシスを持つ。**タイルを黒にする判断には使わない**（`AC-CMP-08`: 2 つの時間は独立） |
| **`epoch` と `heartbeat_mono_ns`** | 受信部の再起動を読み手が知る（epoch が変わったら通し番号を振り直す）。heartbeat が 1 秒より古ければ受信部が止まっている（`mv_ipc_mark_stopped()` で 0 にもする） |

### 1 フィールドあたりの情報（`struct mv_ipc_video_slot`）

画素（伝送形式のまま。1080i なら RFC 4175 pgroup BE、540 ライン、linesize 4,800、2,592,000 バイト）、`second_field`（`FR-CMP-08`）、`rtp_timestamp`、`arrival_mono_ns`／`arrival_real_ns`、MTL の受信時刻、`complete`（欠けたものも渡す。扱いは合成部が決める）、系統番号、形式（width、全体の height、この 1 枚のライン数、linesize、data_size、interlaced、depth、レート）、採用したパケット数（A／B 別）。

### 合成部の読み方（例）

```c
struct mv_ipc_map m;
mv_ipc_open_reader(&m, "multiviewer", 2, err, sizeof err);   /* 系統2 */
const struct mv_ipc_video_header* h = mv_ipc_vh(&m);
/* 59.94Hz の周期ごとに */
uint64_t seq = atomic_load_explicit(&h->latest_seq, memory_order_acquire);
struct mv_ipc_video_slot meta; const uint8_t* px;
if (seq && mv_ipc_video_read(h, seq, &meta, &px) == 0) {
    /* px から縮小してタイルへ書く */
    if (!mv_ipc_video_still_valid(h, seq)) { /* 途中で上書きされた。この周期は前のタイルのまま */ }
}
/* タイルの判断: ch_state が ACTIVE 以外 → 黒＋状態の文字（FR-CMP-11）
 *              最後の到着から 200ms 超 → 黒＋「信号なし」（FR-CMP-12） */
```

最新の 1 枚だけを使ってよく、読み飛ばしは正常です（受け側の都合で古い絵を出さないため）。完全な例は [tools/mv-ipc-consumer.c](tools/mv-ipc-consumer.c) です。

### 音声

`<prefix>-audio` に 64 スロットのリング。1 スロットは st30p の 1 フレーム（既定 10ms）で、最大 960 サンプル × 2ch（S32、インターリーブ、左詰め）。先頭 1ch／2ch だけを置きます（`FR-AUD-04`）。長いフレームは分けて置きます。読み手は通し番号順に読み、新しいブロックが来なければ無音にします（直前のバッファを繰り返さない。`FR-CMP-11` の注記）。

### 権限と後片付け

作るときの権限は既定 0640（`--ipc-mode`）。合成部を受信部と同じグループで動かす想定です。受信部は終了時にオブジェクトを残します（合成部が開いたまま読み続けられるように。次の起動で使い回す）。`--ipc-unlink` で終了時に消します（検証用）。`/dev/shm` は tmpfs のため、再起動で消えます。

## 状態と統計の公開（`--status-json`）

ステップ4（NMOS、REST API）・ステップ5（WebGUI）が読む現在値です。**一時ファイルに書いてから rename で置き換える**ので、読み手が書きかけを読むことはありません。状態が変わったときは即時、それ以外は `--status-interval-ms`（既定 1000ms）ごとに書き換えます。終了時は `"running":false` で書きます。

```json
{"schema":"multiviewer.receiver.status","version":1,"running":true,"pid":1234,
 "epoch":"…","updated_at":"2026-12-06T10:00:00+0900","updated_mono_ns":…,"uptime_s":12.3,"no_signal_ms":1000,
 "ipc":{"enabled":true,"prefix":"multiviewer","video_slots":4,"audio_slots":64},
 "video":[
  {"channel":1,"config_state":"active","config_state_ja":"有効","enabled":true,
   "state":"receiving","state_ja":"受信中","reason":null,"last_rejection":null,
   "sdp":{"file":"/…/cam1.sdp","accepted":true,"session_name":"…","format":{…},"legs":{"a":{…},"b":{…}}},
   "receive":{"legs_used":["a","b"],"legs":{"a":{"state":"receiving","packets":…,"lost_packets":…},…},
              "post_merge":{…},"fields":…,"rate_fps":59.94,"last_field_age_ms":4.1,…},
   "path_diff":{"available":false,"reason":"…"},"adoption":{…},
   "ipc":{"object":"/multiviewer-video1","published":…,"latest_seq":…,"copy_ms_avg":…,"copy_ms_max":…}},
  … 系統 2〜4（常に 4 つ。配列の位置＝系統番号−1）
 ],
 "audio":{…}}
```

| 値 | 意味 |
|---|---|
| `config_state` | `unconfigured`（未設定）／`disabled`（無効。`config_state_ja` は「Leave」）／`rejected`（SDP 拒否。重複と 59.94p の本数超過を含む）／`failed`（受信開始の失敗）／`active`（有効） |
| `state` | ダッシュボードの表示（`FR-GUI-11`）。`active` のときは `waiting`／`receiving`／`no_signal`／`mismatch`、それ以外は `config_state` と同じ |
| `reason` | `rejected`／`failed` の理由（日本語）。**今の状態の理由**なので、拒否したあとも受信や Leave を続けている系統では `null` |
| `last_rejection` | **最後に拒否した操作**（ステップ1e で追加）。無ければ `null`。`at`（時刻）、`t`（受信開始からの秒）、`operation`（`set_source`＝素材の設定／`enable`＝有効に戻す）、`kind`（上の「素材の設定と、拒否したときの動作」の表）、`reason`（日本語）、`sdp_file`（拒否した素材）、`count`（拒否した回数）。その後の操作が成功しても残る |
| `path_diff`、`adoption` | MTL から取れない場合は推定せず `"available":false` と理由（`FR-CHK-25` と同じ方針） |
| `updated_mono_ns` | 書いた時刻（`CLOCK_MONOTONIC`）。読み手は自分の時計と比べて、受信部が止まっていないか（数秒以上古くないか）を判断できる |

ステップ4・5 の読み方: ファイルを開いて JSON として読むだけです（rename による置き換えなので、開いたファイルは常に完全）。`schema` と `version` を確かめ、`video[N-1]` を系統 N として扱います。未知のキーは無視してください（版を上げずに値を足すことがあります）。置き場所は `--status-json` で指定します（本番の置き場所はステップ7 で決めます）。

`--stats-json` は履歴（JSON Lines、出来事と一定間隔の統計。各行に `"channel":N`）、`--summary` は終了時の集計（`key=value`、`videoN.*`／`audio.*`。検証スクリプトが判定に使う）です。ステップ1e で summary に `videoN.rejections`、`videoN.last_rejection.kind`／`reason`（音声は `audio.*`）、`videoN.switches`、`videoN.switchK.sdp`／`first_ms`／`complete_ms`（K は 1 から。受信中の切り替えと有効化の記録）を足しました。

## その他の出力

| 出力 | 内容 |
|---|---|
| 標準出力 | SDP の解釈結果と判定、系統の一覧、出来事（受信状態の変化、系統の有効化・拒否・失敗）、一定間隔の統計 |
| `--field-log` | フィールド 1 枚ごとの記録（CSV、先頭の列が系統番号） |
| `--dump-dir` | 受信したフィールドを伝送形式のまま保存（`ch<N>_field_…`、系統ごとに `--dump-fields` 枚） |

## mv-ipc-consumer（検証用の受け側）

合成部と同じ読み方（自分の 59.94Hz の時計、最新を取りにいく、共有メモリに書かない）で読み、次を記録します。合成はしません。

- 系統ごとに `second_field` が交互か、`rtp_timestamp` が単調に増えるか（`FR-CMP-08`）
- 最後の到着から `--hold-ms`（既定 200）を超えた系統を「保持不可」と判断した時点と、その時の経過（`FR-CMP-12`）
- 受信部の状態表示（`sig`）が「信号なし」に変わった時点（`FR-GUI-11`。上と独立に動くこと、`AC-CMP-08`）
- 系統番号の一貫性（共有メモリの名前・ヘッダ・スロット・送信プログラムが画素に書いた系統番号）
- 到着から取り出しまでの遅れ、読んでいる間の上書き、取り出しが間に合わず読めなかった枚数
- 終了時点での、系統ごとの最後の到着からの経過（`chN.last_arrival_age_at_end_ms`。保持不可・信号なしを観測できる時間があったかの判断に使う）

```bash
mv-ipc-consumer --prefix multiviewer --channels 1,2,3,4 --duration 30 --summary consumer.txt --events events.txt
```

## shm-feeder（合成部への試験入力、検証専用。ステップ1d）

受信部の代わりに、受け渡しの共有メモリへ試験用のフィールドと音声を 59.94Hz で書きます。MTL もネットワークも使いません。ステップ2 の合成部・符号化を、送信プログラムと受信部のスケジューラ（ビジーポーリングで CPU を 1 つずつ占有する）なしで動かすためのものです（要件定義書 付録F-10 の ②）。**製品・systemd のユニットには含めません。**

**取り決めは受信部と同じものを使います。** `src/mv_ipc.h` を読み込み、`src/mv_ipc.c` の書き手の関数（`mv_ipc_video_create`、`mv_ipc_video_begin`／`commit`、`mv_ipc_audio_publish`、`mv_ipc_*_set_state`、`mv_ipc_set_sig`、`mv_ipc_heartbeat`、`mv_ipc_mark_stopped`）で書きます。名前・スロット 4 つ・見出し・seqlock・epoch・heartbeat・状態の値を、このファイルで定義し直していません。

| 項目 | 内容 |
|---|---|
| 共有メモリ | 受信部と同じく 5 つすべてを作る。`--channels` に無い系統は「Leave」（`--off-state unconfigured` で「未設定」） |
| 映像 | 1080i59.94 の 1 フィールド: 1920×540、4:2:2 10bit の pgroup（`MV_IPC_PIX_RFC4175_BE`）、linesize 4,800、2,592,000 バイト、`rate` 60000/1001。BPM／GPM のパケット構造は再現しない |
| 時刻 | `CLOCK_MONOTONIC` の絶対時刻で待つ。k 番目のフィールドの時刻は k × 1001/60000 秒を整数（ns）で計算する（60000 フィールド＝1001 秒ちょうどで区切る。丸めが累積しない）。`arrival_mono_ns` は複写の直前の時刻（受信部の「MTL から受け取った時刻」に当たる） |
| 並び | `rtp_timestamp` は k × 1501.5 の切り捨て（1501／1502 が交互）。`second_field` は k が奇数なら第2 |
| 画素 | 系統ごとの色（1 赤系、2 緑系、3 青系、4 灰）で埋めた 1 フィールドを毎回複写し、各ラインの先頭 12 バイトに送信プログラムと同じ印（"MVTX"、通し番号 k（BE32）、ライン番号（BE16）、第2なら 1、系統番号）。白い縦棒（32 画素）が 1 フィールドに 8 画素ずつ動く（`--bar off` で無し） |
| 音声 | 48kHz・2ch、10ms（480 サンプル）ごと。ch1 1 kHz −6.02 dBFS、ch2 2 kHz −12.04 dBFS。L24 を左詰めの S32 にした値（受信部が書く形と同じ）。480 サンプルは両方の周期の整数倍なので、1 ブロックを一度だけ作って複写する |
| 状態 | 書いている系統は「有効」・受信状態「受信中」。heartbeat は 100ms ごと |
| 停止 | `--stop CH@SEC`（CH は 1〜4、`a`＝音声）で書き込みだけを止める（heartbeat と「有効」はそのまま）。止めてから `--nosig-ms`（既定 1000）で受信状態を「信号なし」にする。`--resume CH@SEC` で再開（時刻・rtp・第1／第2 は時計どおりに進んだものとして続ける） |
| 遅れ | 2 フィールドを超えて遅れたら、今の時刻のフィールドへ飛ぶ（飛ばした数を記録。受け側では `rtp_skipped_fields` と `tag_counter_gaps` に出る） |
| 安全 | 同じ名前の共有メモリを、動いている別のプロセス（受信部や別の shm-feeder）が書いていれば、何もせずに終わる（終了コード 3） |

```bash
shm-feeder --prefix multiviewer --duration 0                    # 映像 4 系統＋音声を Ctrl-C まで
shm-feeder --prefix mv-test --channels 1,2 --audio off          # 系統 1・2 だけ（3・4 は「Leave」）
shm-feeder --prefix mv-test --stop 2@10 --resume 2@20           # 系統2 を 10 秒で止め、20 秒で再開
```

集計（`--summary`）に `feeder.ticks`、`feeder.skipped_ticks`、`feeder.wake_late_ms_max`、`feeder.work_ms_avg`／`max`（1 周期の複写と印の時間）、`feeder.cpu_pct`（1 CPU＝100%）、`feeder.chN.fields`／`rate_fps`／`stopped_at_s`／`nosig_at_s`、`feeder.audio.*` を出します。単体試験は `sudo bash receiver/tests/run-shm-feeder-test.sh`（[SETUP.md](../SETUP.md) の「ステップ1d」）。

## 要件との対応

| 機能 | 要件 ID |
|---|---|
| SDP の解釈（GPM／BPM、interlace のフィールドレート、ptime の方言、L16／L24、先頭 1／2ch、recvonly の無視、DUP による A／B、ts-refclk を判断に使わない） | `IF-VID-06`、`IF-VID-07`、`IF-AUD-01`、`IF-AUD-03`〜`05`、`FR-VID-07`、`FR-VID-08`、`FR-AUD-04` |
| 対応範囲外の SDP を理由つきで拒否（A／B のフォーマット不一致、PsF を含む） | `FR-VID-03`、`FR-VID-09`、`OUT-23`、`IF-VID-01`〜`04`、`IF-AUD-01`〜`02` |
| 素材の重複と 59.94p の本数の判定。拒否したときは元の受信を続け、理由を残す | `FR-SRC-16`、`FR-SRC-17`、`IF-VID-05` |
| 受信中の素材の切り替え（外部からの接続口は含まない）と、所要時間の計測 | `FR-SRC-18`（素地） |
| 無効の系統の表示名「Leave」 | `FR-CMP-11`、`FR-GUI-11` |
| 映像 4 系統＋音声 1 系統、系統番号の固定 | `FR-VID-01`、`FR-VID-06`、`FR-CMP-06`（配置の素地） |
| 系統ごとの独立（拒否・失敗・信号断が他の系統を止めない）、有効／無効 | `FR-VID-03`、`FR-GUI-11`、`FR-PTP-07`（同じ方針） |
| 系統ごとの SSM の Join | 付録F-3 の 7、`IF-VID-04` |
| フィールド単位の受信（`st_frame_data_height()`）と受け渡し（second_field、rtp_timestamp、到着時刻） | `FR-CMP-01`、`FR-CMP-08`、`FR-CMP-09`、付録B、付録F-5 |
| プル型の受け渡し、低遅延・最小バッファ・複写 1 回。4 系統を常に公開するため、合成部は表示モードを切り替えても受信部に触れない | `FR-CMP-11`、`NFR-PER-03`、付録B |
| 1 枚ごとの形式（59.94i と 59.94p が混在するため、合成部は系統ごとに見る） | `FR-CMP-09` |
| 保持上限の判断に使う到着時刻、状態表示と独立した受信状態 | `FR-CMP-12`、`FR-GUI-11`、`AC-CMP-08` |
| ST 2022-7 の 2 ポート受信（マージは MTL） | `FR-VID-02`、`FR-AUD-02` |
| バックエンドの切り替え（kernel socket／AF_XDP） | `CON-HW-04` |
| 系統ごとの損失・補完、経路差、採用割合（取れない値は「取得不可」） | `FR-GUI-15`、`FR-CHK-22`、`FR-CHK-25`（表示の素地） |
| 状態と統計の公開（ステップ4・5 が読む） | `FR-GUI-11`、`FR-GUI-15`、`FR-API-06`（素地） |
| SDP と実ストリームの ptime の食い違い時に実ストリームを優先 | `IF-AUD-04` |
| MTL のスケジューラの分割（帯域枠の設定、lcore の明示、配置のログ） | 付録B「早期に決めるべき事項」7、付録F-7 |
