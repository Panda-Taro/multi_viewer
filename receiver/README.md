# receiver ― ST 2110 受信部（ステップ1a）

映像 1 系統（ST 2110-20）と音声 1 系統（ST 2110-30）を、ST 2022-7 の A 系／B 系で受信する単体プロセス `mv-receiver` です。MTL のパイプライン API（`st20p`／`st30p`）を直接使います（要件定義書 付録B）。

ステップ1a の範囲は受信の中核だけです。4 系統への拡張、合成部への受け渡し（IPC）、合成・エンコード、NMOS、REST API、WebGUI、設定ストア、systemd ユニットは後続のステップで実装します。受信したフィールドは内部のコールバック（`mv_rx_set_field_cb`）に渡します。1b では、ここに合成部への受け渡しをつなぎます。

## ファイル

| パス | 内容 |
|---|---|
| `src/mv_sdp.[ch]` | SDP の解釈と受理判定（libc のみ。MTL 不要） |
| `src/mv_rx.[ch]` | 受信の中核（MTL の初期化、st20p／st30p、受信状態、統計、コールバック） |
| `src/mv_netvsc_guard.[ch]` | Hyper-V 上で MTL を初期化する前の安全確認（付録F-4） |
| `src/main.c` | `mv-receiver`（設定の読み込み、SDP の検証、観察用のコールバック） |
| `tools/mv-sdp-check.c` | `mv-sdp-check`（SDP の解釈と受理判定だけを行う。MTL 不要） |
| `tests/test_sdp.c` | SDP の単体試験（MTL 不要） |
| `tests/samples/` | 試験用 SDP（付録F の再構成、表記のゆれ、拒否されるべきもの、VM のループバック用）。一覧は同ディレクトリの README |

## ビルド

```bash
make -C receiver test                    # SDP の単体試験（MTL 不要）
make -C receiver sdp-check               # mv-sdp-check（MTL 不要）
make -C receiver receiver \
     PKG_CONFIG_PATH=... RPATH_FLAGS=... # mv-receiver（pkg-config mtl を使う）
```

VM での検証では `setup/mtl-loopback/run-receiver-loopback.sh` が `/opt/multiviewer-verify/receiver-loopback/` にビルドします（手順は [SETUP.md](../SETUP.md) の「ステップ1a」）。

## 起動

```bash
sudo mv-receiver --video-sdp video.sdp --audio-sdp audio.sdp \
     --port-a native_af_xdp:enp1s0f0 --port-b native_af_xdp:enp1s0f1 \
     --stats-interval 5 --stats-json stats.jsonl --summary summary.txt
```

- **系統（A／B）は SDP の `a=group:DUP` で決めます**（`FR-VID-07`③）。mid が `PRIMARY`／`SECONDARY`（大文字小文字を問わない）ならその名前で、それ以外なら行の並びで決めます。`a=group:DUP` が無ければ A 系だけの 1 系統です
- **SSM の Join は系統ごとに、その系統の `a=source-filter` の source IP で行います**（付録F-3 の 7）
- **バックエンドはポート名で切り替えます**（`CON-HW-04`）。`kernel:<if>` は kernel socket（VM の検証用）、`native_af_xdp:<if>` は AF_XDP（本番）、PCI アドレスは DPDK（`--sip-a` 等で IP の指定が必要）です
- `--port-b` を省略すると A 系だけを受信します（冗長なし）。A 系と B 系に同じポート名は指定できません（MTL がセッションの 2 ポートをポート名で対応付けるため）
- `--check-sdp` は SDP を解釈・検証した結果だけを出して終了します（MTL を初期化しません）。`--preflight` は安全確認までで終了します

設定はコマンドラインの代わりに設定ファイルでも与えられます（キーはオプション名から `--` を除いたもの。コマンドラインが優先）。

```ini
# receiver.conf
video-sdp = /path/to/video.sdp
audio-sdp = /path/to/audio.sdp
port-a = native_af_xdp:enp1s0f0
port-b = native_af_xdp:enp1s0f1
stats-interval = 5
summary = /path/to/summary.txt
```

```bash
sudo mv-receiver --config receiver.conf
```

オプションの一覧は `mv-receiver --help` で表示します。終了コードは 0＝正常、1＝引数・設定の誤り等、2＝SDP を拒否、3＝安全確認で中止または MTL の初期化・セッション作成に失敗 です。

## 出力

| 出力 | 内容 |
|---|---|
| 標準出力 | SDP の解釈結果と判定、受信状態の変化（出来事）、一定間隔の統計 |
| `--stats-json` | 出来事と統計の JSON Lines（`type` が `event`／`video`／`audio`） |
| `--summary` | 終了時の集計（`key=value`。検証スクリプトが判定に使う） |
| `--field-log` | フィールド 1 枚ごとの記録（CSV） |
| `--dump-dir` | 受信したフィールドを伝送形式（RFC 4175 pgroup）のまま保存（`--dump-fields` 枚） |

MTL から取れない値は推定せず「取得不可」と理由を出します（`FR-CHK-25` と同じ方針）。

## 要件との対応（ステップ1a）

| 機能 | 要件 ID |
|---|---|
| SDP の解釈（GPM／BPM、interlace のフィールドレート、ptime の方言、L16／L24、先頭 1／2ch、recvonly の無視、DUP による A／B、ts-refclk を判断に使わない） | `IF-VID-06`、`IF-VID-07`、`IF-AUD-01`、`IF-AUD-03`〜`05`、`FR-VID-07`、`FR-VID-08`、`FR-AUD-04` |
| 対応範囲外の SDP を理由つきで拒否 | `FR-VID-03`、`IF-VID-01`〜`05`、`IF-AUD-01`〜`02` |
| 系統ごとの SSM の Join | 付録F-3 の 7、`IF-VID-04` |
| フィールド単位の受信（`st_frame_data_height()`） | `FR-CMP-01`、`FR-CMP-08`、付録B、付録F-5 |
| ST 2022-7 の 2 ポート受信（マージは MTL） | `FR-VID-02`、`FR-AUD-02` |
| バックエンドの切り替え（kernel socket／AF_XDP） | `CON-HW-04` |
| 系統ごとの損失・補完、経路差、許容範囲の判定（暫定基準）、採用割合 | `FR-GUI-15`、`FR-CHK-22`（表示の素地） |
| 受信状態（受信中／信号なし。約 1 秒） | `FR-GUI-11`（判定の素地） |
| SDP と実ストリームの ptime の食い違い時に実ストリームを優先 | `IF-AUD-04` |
