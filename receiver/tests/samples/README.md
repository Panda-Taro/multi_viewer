# 試験用 SDP

受信部（`receiver/`）の単体試験（`tests/test_sdp.c`）と、VM のループバック検証（`setup/mtl-loopback/run-receiver-loopback.sh`（ステップ1a）、`run-receiver-1b-loopback.sh`（ステップ1b））で使う SDP です。`.gitignore` は `*.sdp` を除外しているため、試験用の SDP はこのディレクトリの直下にだけ置きます（サブディレクトリは除外されます）。

**実機から持ち帰った生の SDP は置かないでください**（実アドレスを含むため）。

## 付録F の再構成（`appf-*`）

要件定義書 付録F-1／F-2 の表から組み立てたもので、**実機の生の SDP ではありません。** 付録F に SDP の本文は記録されていないため、表に無い項目は推定です（ペイロードタイプ 96／97、mid 名 `PRIMARY`／`SECONDARY`、`a=mediaclk:direct=0`、`c=` の TTL /64）。アドレス・ポート・source IP・フォーマット・`ptime`・`ts-refclk`・`a=recvonly`・`channel-order` は付録F のとおりです（送信元 IP・マルチキャストアドレス・GM 識別子・Sender 名は、付録F と同じ架空の値です）。

| ファイル | 元 | 要点 |
|---|---|---|
| `appf-xscend-video.sdp` | F-1 Xscend | BPM、TROFF=622、ドメイン55 |
| `appf-fa1616-video.sdp` | F-1 FA-1616 | GPM、ドメイン127（GM 全ゼロ）、`a=recvonly` |
| `appf-xscend-audio.sdp` | F-2 Xscend | L24/48000/8、`ptime:0.125` |
| `appf-fa1616-audio.sdp` | F-2 FA-1616 | L24/48000/8、`ptime:0.12`、`channel-order=SMPTE2110.(U08)` |

## 受理されるべき変種（`ok-*`）

| ファイル | 確かめること |
|---|---|
| `ok-video-mid-lowercase.sdp` | mid が小文字（`primary`／`secondary`） |
| `ok-video-mid-swapped.sdp` | `a=group:DUP SECONDARY PRIMARY` で m= も SECONDARY が先。PRIMARY が A 系になる |
| `ok-video-mid-order-only.sdp` | mid が `1`／`2`。行の並びで A／B を決める |
| `ok-video-no-pm.sdp` | PM が無い（警告のみ） |
| `ok-video-1080p5994.sdp` | 1080/59.94p（`IF-VID-01`。出力 59.94fps、1 枚 1,080 ライン） |
| `ok-video-no-source-filter.sdp` | マルチキャストで source-filter が無い（通常は警告、`--strict-sdp` で拒否） |
| `ok-video-single-leg.sdp` | `a=group:DUP` が無い（A 系のみ） |
| `ok-audio-ptime1.sdp` | `ptime:1` |
| `ok-audio-l16-2ch.sdp` | L16 2ch |
| `ok-audio-no-ptime.sdp` | ptime が無い（1ms とみなして警告） |
| `ok-audio-l24-1ch.sdp` | rtpmap にチャンネル数が無い（1ch） |

## 拒否されるべきもの（`ng-*`、`FR-VID-03`）

| ファイル | 拒否の理由 |
|---|---|
| `ng-video-1080p2997.sdp` | 1080p29.97（1080/59.94i と 1080/59.94p 以外、`IF-VID-02`） |
| `ng-video-720p5994.sdp` | 720p59.94（同上） |
| `ng-video-1080i50.sdp` | 1080i50（同上） |
| `ng-video-rgb.sdp` | RGB（`IF-VID-03`） |
| `ng-video-pm-unknown.sdp` | 未知の PM（`IF-VID-06`） |
| `ng-video-segmented.sdp` | PsF（segmented、`OUT-23`） |
| `ng-video-depth16.sdp` | depth=16 |
| `ng-video-ab-mismatch.sdp` | A 系と B 系で PM が異なる（`FR-VID-09`） |
| `ng-video-jxsv.sdp` | ST 2110-22（JPEG XS、`IF-VID-04`） |
| `ng-video-no-conn.sdp` | `c=` が無い |
| `ng-video-ipv6.sdp` | IPv6 |
| `ng-video-dup-missing-mid.sdp` | `a=group:DUP` の mid に対応する m= が無い |
| `ng-audio-am824.sdp` | AM824（ST 2110-31、`IF-AUD-01`） |
| `ng-audio-44k.sdp` | 44.1kHz（`IF-AUD-02`） |
| `ng-audio-ptime20.sdp` | `ptime:20`（どの有効値にも正規化できない） |
| `ng-audio-pkt-too-large.sdp` | 16ch・1ms（1 パケット 2,304 バイト） |

## VM のループバック検証用（`lb-*`）

`kernel:lo` で `127.0.0.1` へユニキャストで送る SDP です（パケットは NIC に出ません）。`a=group:DUP` で A 系／B 系を持ちますが、VM では A 系だけを使います（MTL の 2 ポートに同じ `kernel:lo` を指定できないため。SETUP.md 参照）。

ステップ1b の 4 系統の検証では、映像の 4 本をそれぞれ系統1〜4 に割り当てます（宛先ポートは系統ごとに重ならない）。

| ファイル | 内容 | ポート（A／B） | 1b での系統 |
|---|---|---|---|
| `lb-video-bpm-refclk55.sdp` | 1080i59.94 BPM、ドメイン55、`a=recvonly` | 20000／20100 | 1 |
| `lb-video-gpm-refclk127.sdp` | 1080i59.94 GPM、ドメイン127（GM 全ゼロ） | 20200／20300 | 2 |
| `lb-video-ch3-bpm-refclk0.sdp` | 1080i59.94 BPM、ドメイン0 | 20400／20500 | 3 |
| `lb-video-ch4-gpm-refclk1.sdp` | 1080i59.94 GPM、ドメイン1、`a=recvonly` | 20600／20700 | 4 |

ステップ1e（試験 U）では、1080/59.94p の 3 本も使います。

| ファイル | 内容 | ポート（A／B） | 1e での使い方 |
|---|---|---|---|
| `lb-video-p1-1080p5994-bpm.sdp` | 1080/59.94p BPM、ドメイン1 | 20800／20900 | 1 本目 |
| `lb-video-p2-1080p5994-gpm.sdp` | 1080/59.94p GPM | 21000／21100 | 2 本目 |
| `lb-video-p3-1080p5994-gpm.sdp` | 1080/59.94p GPM | 21200／21300 | 3 本目。拒否されることの確認だけに使い、送信しない |

音声:

| ファイル | 内容 | ポート（A／B） |
|---|---|---|
| `lb-audio-ptime0125.sdp` | L24/48000/8、`ptime:0.125`、ドメイン55 | 30000／30100 |
| `lb-audio-ptime012.sdp` | L24/48000/8、`ptime:0.12`、ドメイン127 | 30200／30300 |
| `lb-audio-ptime1.sdp` | L24/48000/8、`ptime:1`、ドメイン55（1b の検証の既定） | 30400／30500 |
| `lb-audio-ptime-mismatch.sdp` | 宛先は `lb-audio-ptime0125` と同じで `ptime:1` と記載（受信側に与え、実ストリームの 125µs を優先できるかを見る。`IF-AUD-04`） | 30000／30100 |
