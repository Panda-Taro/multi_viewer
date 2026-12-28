# MultiViewer 構築・動作確認手順書

## 本書の位置づけ

本書は、MultiViewer を **Ubuntu Server の実機で構築し、動作を確認するための手順書** です。

- 開発（コードとスクリプトの作成）は Windows の開発環境（PC③）で行います。開発中の実機（PC④）でのビルド・起動・ログ確認は、Claude が SSH 経由で行います。開発環境は ST 2110 のストリーム環境から分離しています
- 実装は全 8 ステップに分けて進めます。本書もステップごとに検証手順を追記し、ステップ7で完成させます
- 受け入れ基準（[要件定義書](MultiViewer要件定義書.md) 第9章）の最終判定は、すべて実機で人が行います
- 制御用 NIC の設定変更を伴う試験（`FR-GUI-25`、`AC-GUI-02`、`AC-GUI-09`）は、SSH が切れるおそれがあるため、毎回、人の許可を得てから行います
- 実機への SSH の接続先は、別名 `ms01` で書きます。IP アドレスは PC③ の `~/.ssh/config` に置き、リポジトリには書きません

| ステップ | 本書の該当箇所 |
|---|---|
| 0 | [ステップ0：環境検証](#ステップ0環境検証) |
| 1a | [ステップ1a：受信部の中核（ST 2110 受信）](#ステップ1a受信部の中核st-2110-受信) |
| 1b | [ステップ1b：4 系統化と、合成部への受け渡し](#ステップ1b4-系統化と合成部への受け渡し) |
| 1c | [ステップ1c：MTL のスケジューラの分割](#ステップ1cmtl-のスケジューラの分割) |
| 2〜7 | 各ステップの完了時に追記します |

---

## ステップ0：環境検証

### 目的

確定済みのソフトウェアスタック（要件定義書 付録B）が、デプロイ先の Ubuntu Server 26.04 LTS 系の実機で本当にビルド・動作できるかを、アプリケーションを作り始める前に確かめます（付録A-4 留意点7）。ここで問題が見つかった場合は、OS バージョンの見直しなど前提そのものを再検討します。

ハードウェアを移設したときに、移設先が要件を満たすかを確認する用途にも使えます（`NFR-MNT-02`）。

使用するスクリプトは `setup/verify-environment.sh` です。**本番セットアップ（`setup.sh`、ステップ7で作成）とは別物で、本番環境は作りません。**

### このスクリプトが行わないこと

安心して実行できるよう、次のことは **一切行いません**。

| 行わないこと | 補足 |
|---|---|
| ネットワーク設定の変更 | NIC の IP アドレス、netplan、ルーティングには触れません（`NFR-DEP-06`） |
| サーバーの再起動 | 自動でも手動の促しでも、再起動はしません（`NFR-DEP-06`） |
| 既存サービスの停止・無効化 | avahi-daemon、systemd-timesyncd、chrony 等も含め、状態を読むだけです。時刻同期デーモンの停止・無効化（`NFR-DEP-11`）は、ステップ7の本番セットアップで行います |
| 既存パッケージの削除・ダウングレード | `apt-get --no-remove` を使い、削除が必要になる場合は導入自体を中止します |
| 永続設定の書き換え | `/etc/sysctl.conf` 等は変更しません。hugepages は現在値を読むだけです |
| NIC への XDP プログラムの装着 | ドライバによってはリンクが瞬断するため、AF_XDP の可否はドライバ情報から判断します |
| PTP パケットの送出 | ptp4l は、存在しないインターフェース名を指定して設定の解釈だけを確かめます |
| 外部への待ち受け | MediaMTX は 127.0.0.1 だけで数秒起動して止めます |
| 本番ディレクトリの作成 | `/opt/multiviewer/` は作りません（`NFR-DEP-08`）。`/usr/local` にも書き込みません |

システムに対して行う変更は、次の 2 つだけです。

1. **apt による依存パッケージの追加**（ビルドツール、ライブラリの開発用パッケージ、ethtool、vainfo、VAAPI ドライバ等）
2. **`/opt/multiviewer-verify/` 配下への書き込み**（ソース、ビルド成果物、ログ）

### 前提条件

| 項目 | 内容 |
|---|---|
| OS | Ubuntu Server 26.04 LTS 系（`CON-HW-01`） |
| 権限 | sudo を実行できるユーザー |
| インターネット | 制御用 NIC 経由で GitHub と Ubuntu のパッケージリポジトリに到達できること（構築時のみ、`CON-OPS-06`） |
| ディスク | `/opt` に **約 6GiB 以上の空き**を推奨（必要量の見積もりは約 3.8GiB。検証用 VM での実測に基づく見積もりに 1.5 倍の余裕を見ています。内訳は手順3の「必要なディスク容量」）。`/usr` と同じファイルシステムの場合は、apt で導入する依存パッケージの分（約 1.5GiB）も含みます。依存パッケージが導入済みなら、必要量は約 2.4GiB です |
| 復旧手段 | 物理コンソール（HDMI＋キーボード）を確保しておくこと（`CON-HW-07`）。本スクリプトはネットワーク設定に触れませんが、構築作業の基本として確保してください |

プロキシ経由でインターネットに出る環境では、`http_proxy` / `https_proxy` を設定したうえで `sudo -E` で実行してください。

### 手順1：スクリプトを実機に配置する

正式な導入・更新は方法A、開発中は方法B で配置します。

**方法A：実機で GitHub から取得する（正式な導入・更新の手順）**

```bash
cd ~
git clone https://github.com/Panda-Taro/multi_viewer.git
cd multi_viewer
```

更新するときは、`~/multi_viewer` で `git pull` を実行します。

**方法B：Windows の開発環境から SSH で転送する（開発中の手順）**

PC③ の PowerShell で次を実行します。方法A の `~/multi_viewer` と混ざらないよう、`~/multi_viewer-dev` に置きます。

```powershell
cd D:\development\004_MultiViewer
ssh ms01 "mkdir -p ~/multi_viewer-dev"
scp -r setup receiver ms01:multi_viewer-dev/
```

- 以降の手順は、`~/multi_viewer-dev` をリポジトリの最上位と読み替えます
- `scp` は、PC③ で削除したファイルを実機から消しません。ファイルを削除・改名したときは、転送先の古いファイルも削除します
- 実機が未接続のため、この転送手順は未確認です

### 手順2：実行する

SSH が切断されても処理が止まらないように、`tmux` の中で実行することを推奨します。

```bash
tmux new -s verify
sudo bash setup/verify-environment.sh        # リポジトリの最上位（方法Bの場合は ~/multi_viewer-dev）で実行する
```

- **所要時間の目安：30〜60 分**（大半は DPDK と FFmpeg のビルド。CPU 性能によって変わります）
- 途中で SSH が切れた場合は、再接続後に `tmux attach -t verify` で画面に戻れます
- 実行中にキー入力を求められることはありません

**情報収集だけを行う場合（何も導入しない）**

```bash
sudo bash setup/verify-environment.sh --info-only
```

フェーズA（読み取りのみ）だけを実行します。apt での導入もビルドも行いません。ハードウェア移設先の事前確認に使えます。

**再実行について**

何度実行しても問題ありません。ビルドは毎回 `/opt/multiviewer-verify/src` と `/opt/multiviewer-verify/prefix` を作り直します（前回の成果物はビルド前に削除するため、A-05 ではその分も空きとして数えます）。ログは消さずに蓄積します。

ディスク容量を節約するため、各ビルドが成功したら、以降で使わないソースと中間生成物をその場で削除します（導入物は `prefix` に、ログは `logs` に残ります）。ビルドに失敗した場合は、調査のため削除しません。

**検証用 VM で実行する場合**

NIC・GPU 等を持たない VM では、ハードウェア判定は必ず FAIL になります。これは想定内で、対処は不要です。VM での実行は「ソフトウェア判定」（このOSでスタックがビルドでき、自前のプロセスからリンクできるか）を確かめるためのものです。VM でソフトウェア判定が PASS になれば、ステップ1の実装に着手できます。ハードウェア判定は、対象機（デプロイ先の実機）で改めて確認します。

### 手順3：結果を読む

スクリプトは次の 6 フェーズを順に実行します。途中のフェーズが失敗しても、後続のフェーズを可能な範囲で続行し、最後に結果一覧を表示します。

| フェーズ | 内容 |
|---|---|
| A | 環境情報の収集（OS、CPU の P-core/E-core 構成、メモリ、ディスク（必要容量の見積もり）、NIC、PTP タイムスタンプ能力、AF_XDP、GPU/VAAPI、hugepages、インターネット到達性、時刻同期デーモンの検出） |
| B | 依存パッケージの導入 |
| C | MTL のビルド（xdp-tools/libbpf → DPDK＋MTL パッチ → MTL）、MtlManager（AF_XDP 用の常駐プロセス）が生成されることの確認、**自前のプロセスから libmtl をリンクできることの確認**（下記「開発ライブラリのリンク確認」）。Ubuntu 26.04 向けのビルド上の回避策を適用します（下記「ビルド上の回避策」） |
| D | FFmpeg のビルド（MTL 連携プラグインなし）、VAAPI 対応でビルドされたかの確認、**自前のプロセスから FFmpeg のライブラリをリンクできることの確認**、VAAPI デバイスでの GPU 縮小と H.264 試験エンコード（B フレームが無いことの確認） |
| E | MediaMTX の取得、WHEP の応答と STUN/TURN 無効化設定の確認 |
| F | linuxptp のビルド、`clientOnly` 設定の確認 |

#### 判定は 2 系統に分かれます

1 回の実行で、次の 2 つの判定がそれぞれ出ます。

| 系統 | 何を判定するか | 含まれる項目 |
|---|---|---|
| **ソフトウェア判定** | このOSで確定スタック（要件定義書 付録B）がビルドでき、自前のプロセスからリンクできるか | A-01（OS）、A-02（カーネルの AF_XDP 機能）、A-14（インターネット到達）、A-15（時刻同期デーモン）、B-01〜B-03、C-01〜C-07、D-01、D-03、D-05〜D-07、E-01〜E-03、F-01、F-02 |
| **ハードウェア判定** | この機械が要件（`CON-HW-*` 等）を満たすか | A-01b（CPU アーキテクチャ）、A-03〜A-13（CPU、メモリ、ディスク、NIC、PTP タイムスタンプ、GPU/VAAPI、hugepages）、D-03b（VAAPI デバイスが使えるか）、D-04（h264_vaapi の実エンコード） |

フェーズD は、GPU が無くても確認できる「FFmpeg が VAAPI 対応でビルドされたか」（D-03）とリンク確認（D-06・D-07）をソフトウェア判定に、実際に GPU を使う D-03b・D-04 をハードウェア判定に分けています。

以前あった D-02（FFmpeg の MTL 連携プラグインの確認）は廃止しました。要件定義書 v4.3 で、プラグインは本線で使わないことが確定したためです（付録B）。

#### 開発ライブラリのリンク確認（C-06・C-07・D-06・D-07）

本システムは、libmtl と FFmpeg（`libavcodec`・`libavutil`・`libavformat`）を、CLI ではなく**自前のプロセスからライブラリとして**使います（要件定義書 付録B）。そこで、ステップ1・2 で最初に必要になる API を呼ぶ最小の C ソースを作り、コンパイルとリンクができることを確かめます。**生成した実行ファイルは実行しません。** このため、GPU や ST 2110 用の NIC が無い VM でも判定できます。

| 項目 | 確認内容 |
|---|---|
| C-06 MTL の開発構成 | `pkg-config --cflags --libs mtl` が成功し、ヘッダ（`st_pipeline_api.h`、`st20_api.h`、`st30_pipeline_api.h` 等）が配置されていること |
| C-07 libmtl のリンク確認 | `mtl_init`、`st20p_rx_create`（`interlaced`、2 ポート）、`st20p_rx_get_frame`（フィールドの高さ・`second_field`・`rtp_timestamp`）、`st30p_rx_create` 等を呼ぶ最小ソースをコンパイル・リンクできること |
| D-06 FFmpeg の開発構成 | `pkg-config --cflags --libs libavcodec libavutil libavformat` が成功し、本スクリプトでビルドした FFmpeg（n7.0.3）を参照していること |
| D-07 libav のリンク確認 | `avcodec_find_encoder_by_name("h264_vaapi")`・`("libopus")`、`av_hwdevice_ctx_create`（VAAPI）、`avformat_alloc_output_context2` 等を呼ぶ最小ソースをコンパイル・リンクできること |

最小ソースに書いた設定値（1080i59.94、L24・8ch・125µs など）は、API があることをコンパイラに確かめさせるための仮の値です。ステップ1 の設計を決めるものではありません。ソースは `/opt/multiviewer-verify/tmp/linkcheck/` に、コンパイルの記録は `build-*/mtl-linkcheck.log`・`build-*/av-linkcheck.log` に残ります。

結果一覧は系統ごとに表示され、最後に次のような最終判定が出ます（検証用 VM での例）。

```
 ■ ソフトウェア判定の項目 … このOSで確定スタック（付録B）がビルド・リンクできるか
 [PASS] A-01  OS
               理由: Ubuntu 26.04.1 LTS
               要件: CON-HW-01
 ...
 ■ ハードウェア判定の項目 … この機械が要件（CON-HW-* 等）を満たすか
 [FAIL] A-06  物理NICポート数
               理由: 1ポート。メディア用2＋制御用1の計3ポート以上が必要
               要件: CON-HW-02, CON-HW-03
 ...
=============================================================================
 最終判定
-----------------------------------------------------------------------------
 ソフトウェア判定: PASS
 ハードウェア判定: FAIL（FAIL 6件）
-----------------------------------------------------------------------------
 ステップ1に進む条件（2段階）
   ソフトウェア判定が PASS（検証用 VM で可） → ステップ1の実装に着手してよい
   対象機でハードウェア判定が PASS           → ステップ1の実機での検証に進んでよい
-----------------------------------------------------------------------------
 → ソフトウェア判定は PASS です。ステップ1の実装に着手できます。
   この機械はハードウェア要件を満たしていない（または確認できない）ため、
   ステップ1の実機での検証は、対象機（デプロイ先の実機）で本スクリプトを実行し、
   ハードウェア判定が PASS になってから行ってください。
```

| 表示 | 意味 |
|---|---|
| PASS | 要件を満たしている |
| FAIL | 要件を満たしていない。「要件」欄の要件 ID に抵触する |
| WARN | 要件上は許容範囲だが、注意が必要（例：メモリが推奨値未満、PTP がソフトウェアタイムスタンプのみ） |
| SKIP | 前の段階の失敗、またはディスク容量不足のため実施できなかった（理由欄に記載） |

各系統の判定は、FAIL が 1 件でもあれば **FAIL**、FAIL が無くても SKIP があれば **未確定**、それ以外は **PASS** です。

| ソフトウェア判定 | ハードウェア判定 | 意味と次の行動 |
|---|---|---|
| PASS | PASS | ステップ1の実装に着手でき、この機械が対象機であれば実機での検証にも進めます（WARN があれば内容を報告） |
| PASS | FAIL／未確定 | このOSでスタックがビルド・リンクできる。ステップ1の実装に着手できます。この機械は対象外（VM 等）のため、実機での検証は対象機での再実行の後です |
| FAIL | — | このOSで確定スタックがビルド・リンクできない。ステップ1には着手せず、報告して判断を仰ぎます（代替手段に切り替えない、`CON-SW-06`） |
| 未確定 | — | 前段の失敗や容量不足で一部を実施できていない。原因を解消して再実行します |

**ステップ1に進む条件は 2 段階です。**

| 判定 | 満たすべきこと | 許可されること |
|---|---|---|
| **ソフトウェア判定が PASS**（検証用 VM で可） | スタックが Ubuntu 26.04 でビルドでき、自前のプロセスからリンクできる | **ステップ1の実装に着手してよい** |
| **対象機でハードウェア判定が PASS** | NIC、AF_XDP、PTP タイムスタンプ、GPU 等が要件を満たす | **ステップ1の実機での検証に進んでよい** |

実装は Windows 上で行い、ハードウェアを必要としません。このため、対象機の準備を待たずに実装を始められます。ただし、**実装したものが正しいかは、対象機での検証が済むまで確定しません。**

結果一覧（TSV）の先頭列 `category` は、`SW`（ソフトウェア判定）または `HW`（ハードウェア判定）です。

#### 必要なディスク容量

A-05 に、本スクリプトが必要とする容量の見積もりが表示されます。「作業中に増える量」は、検証用 VM での実測（各ビルドの直後、中間生成物を削除する前に増えていた量：DPDK 約 1.8GiB、FFmpeg 約 0.5GiB、その他は各 0.1GiB 以下）に余裕を加えた値です。判定は、必要量に 1.5 倍の余裕を見ています。

| フェーズ | 作業中に増える量 | 完了後に残る量 |
|---|---|---|
| B 依存パッケージ（`/usr` 側） | 約 1.5GiB（未実測） | 約 1.5GiB（未実測） |
| C xdp-tools / libbpf | 約 0.15GiB | 約 0.02GiB |
| C DPDK＋MTL パッチ | 約 2.3GiB | 約 0.6GiB |
| C MTL | 約 0.2GiB | 約 0.1GiB |
| D FFmpeg | 約 0.7GiB | 約 0.15GiB |
| E MediaMTX | 約 0.15GiB | 約 0.12GiB |
| F linuxptp | 約 0.05GiB | 約 0.01GiB |

- 各ビルドの後に中間生成物を削除するため、`/opt` 側のピークは DPDK のビルド中の約 2.4GiB です。`/usr` と `/opt` が同じファイルシステムなら、apt の分と合わせて**約 3.8GiB** になります
- 推奨は、その 1.5 倍の **約 5.7GiB 以上の空き** です。依存パッケージが導入済みの場合（2 回目以降の実行）は、必要量 約 2.4GiB、推奨 約 3.5GiB です
- 完了後に `/opt/multiviewer-verify` に残るのは約 1.0GiB です（見積もり。不要になれば削除できます）
- 「完了後に残る量」と依存パッケージの量は、個別には実測していない見積もりです。終了時に表示される「/opt/multiviewer-verify の現在の使用量」が、残る量の合計の実測に当たります
- MTL のソースは、リンク確認（C-07）が終わった時点で削除します。FFmpeg は MTL 連携プラグインなしでビルドするため、MTL のソースを使いません
- 各ビルドの前に空きを確認し、明らかに足りない場合（DPDK は 1GiB 未満、FFmpeg は 512MiB 未満、その他は 256MiB 未満）は、ファイルシステムを満杯にしないようビルドを始めずに SKIP とします。理由欄に「空き何 GiB、必要見込み何 GiB」が出ます
- 結果一覧の後に「ディスク使用量」として、各ビルドで実際に増えた量（実測）が出ます。見積もりの見直しに使うため、報告に含めてください

#### ビルド上の回避策（`CON-SW-07` の記録）

Ubuntu 26.04（GCC 15.2.0 / glibc 2.43）で、固定版のソースが `-Werror` によりビルドに失敗する問題への対処です。**ビルドフラグの調整だけ**で、ソースへのパッチ、版の変更、コンパイラの変更は行っていません（`CON-SW-06`）。詳細はスクリプト冒頭のコメントにあります。

| 対象 | 症状 | 原因 | 対処 |
|---|---|---|---|
| libbpf v1.5.0（C-02） | `libbpf.c:8183` の「assignment discards 'const' qualifier」が致命エラー | glibc 2.43 で `strchr`/`strstr` 等が「引数が const なら const を返す」マクロになった。`_GNU_SOURCE` を定義すると言語標準の指定にかかわらず有効になり、`libbpf.c` は `_GNU_SOURCE` を定義している | 環境変数 `EXTRA_CFLAGS="-std=gnu89 -Wno-error=discarded-qualifiers"`。libbpf だけに効く。`-std=gnu89` は libbpf 自身の Makefile が指定する言語標準で、xdp-tools 経由のビルドで落ちていたものを戻す |
| MTL v26.09（C-04） | `st40_pipeline_rx.c` の `snprintf` が `-Wformat-truncation` で致命エラー | MTL は meson の `werror` オプションではなく、`-Werror` を各ターゲットの引数に直接追加している（`lib/meson.build` 91行ほか）。このため `-Dwerror=false` は効かない | 環境変数 `CFLAGS`／`CXXFLAGS="-Wno-error=format-truncation"`。MTL のビルドだけに効く |

ビルドが失敗した場合は、`-Werror` で止まった警告の種類が理由欄に出ます。MTL は失敗時に診断用の継続ビルド（`ninja -k 0`）を行い、止まる警告をすべてログ（`build-*/mtl-diag.log`）に残します。

### 手順4：報告する

結果にかかわらず、次のファイルを開発側に共有してください。

| ファイル | 場所 |
|---|---|
| 全体ログ | `/opt/multiviewer-verify/logs/verify-YYYYMMDD-HHMMSS.log` |
| 結果一覧（TSV） | `/opt/multiviewer-verify/logs/verify-YYYYMMDD-HHMMSS-summary.tsv` |
| 個別のビルドログ | `/opt/multiviewer-verify/logs/build-YYYYMMDD-HHMMSS/*.log` |

あわせて、画面の最後に出る **最終判定**（ソフトウェア判定・ハードウェア判定）と **ディスク使用量** の欄も報告してください。

**FAIL が出た場合** は、特に次の点を報告してください。

1. 結果一覧の FAIL の行（系統、項目 ID、理由、要件 ID）
2. ビルドの失敗であれば、画面に表示された「エラー箇所の抜粋」と「-Werror で止まった警告」、該当する個別ビルドログ（例：`build-*/xdp-tools.log`、`build-*/dpdk.log`、`build-*/mtl.log`、`build-*/mtl-diag.log`、`build-*/ffmpeg.log`）。リンク確認の失敗であれば `build-*/mtl-linkcheck.log`・`build-*/av-linkcheck.log`
3. 何か手を加えて再実行した場合は、その内容

FAIL が出ても、**別の方式（別のライブラリやコンテナ等）で代替してはいけません。** 付録B のソフトウェアスタックは確定事項で、変更が必要な場合は判断内容と根拠を報告し、承認を得てから進めます（`CON-SW-06`）。

ログをまとめて持ち出す場合の例：

```bash
sudo tar -czf ~/verify-logs.tar.gz -C /opt/multiviewer-verify logs
sudo chown "$USER" ~/verify-logs.tar.gz
```

### 追加検証：MTL のインターレース受信のループバック実測（ステップ0 追補4）

ソフトウェア判定が PASS した環境（検証用 VM で可）で行います。付録B（v4.3）で確定した受信方式が前提としている MTL の挙動を、実行時に確かめます。

| 項目 | 確認すること | 関係する要件 |
|---|---|---|
| 1 | `interlaced=true` で受信したバッファに入るのが 1 フィールド（1920×540）であること | `FR-CMP-01`、付録A-7 |
| 2 | `second_field` で第1／第2フィールドを区別できること | `FR-CMP-08` |
| 3 | フィールドが時刻順に到着すること（交互に並び、逆転しない） | `FR-CMP-08` |
| 4 | 各フィールドの `rtp_timestamp` が異なり、増分が 1 フィールド分（90000÷59.94 ≒ 1501.5）であること | 付録A-2、`FR-CHK-27` |
| 5 | 受信レートが 59.94 フィールド/秒であること（29.97 ではない） | `FR-CMP-07` |

#### 方式

- MTL の **kernel socket バックエンド**で、ループバックインターフェース `lo` を使い、同じプロセスの中で MTL の送信（TX）から MTL の受信（RX）へ流します。宛先は `127.0.0.1` で、**パケットは NIC に出ません**。上流の MTL は、この形（`kernel:lo` で st20p を送受信）の設定例を同梱しています
- 送信は 1920×1080 インターレース、59.94 フィールド/秒（SDP の `exactframerate=30000/1001` ＋ `interlace` に当たる）、YCbCr 4:2:2 10bit です。各フィールドの全ラインに、送信側の通し番号・ライン番号・第1／第2の別を埋め込み、第1と第2で異なる値で塗りつぶします。受信側はこれを読んで、別々のフィールドが届いているか、1 つのバッファに 1 つのフィールドだけが入っているかを確かめます
- 試験プログラムは `setup/mtl-loopback/` にあります（検証専用。本体のソースツリーとは別です）。ビルドした実行ファイルは `/opt/multiviewer-verify/loopback/` に置きます

#### 安全上の配慮

| 配慮 | 内容 |
|---|---|
| ネットワーク設定を変更しない | `ip`・`tc`・`netplan`・`ethtool`・`sysctl net.*` を使いません。`lo` が UP でなければ、変更せずに止まります |
| SSH の NIC に触れない（安全確認） | Hyper-V 上では、MTL が使う DPDK の部品（`vdev_netvsc`）が自動で動き、**IP アドレスを持たない** NetVSC インターフェース（Hyper-V の仮想 NIC）に TAP を被せます。SSH の NIC は IP アドレスを持つため対象外ですが、念のため、MTL を初期化する前に毎回、すべての NetVSC インターフェースが IP アドレスを持つことを読み取りだけで確かめ、確かめられなければ実行しません |
| hugepages は一時確保だけ | 2MiB の hugepages を `/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages` に書いて一時的に増やし、終了時（正常・異常・Ctrl+C のいずれでも）に元の値へ戻します。足りていれば変更しません。[条件](#hugepages-の条件)を満たさなければ、何も変更せず中止します。永続設定（`/etc/sysctl.conf` 等）には書きません |
| 負荷を抑える | 試験は `nice -n 10` で動かし、時間の上限（既定 103 秒）を設けます。記録は 10 秒です |
| その他 | 再起動・サービスの停止・パッケージの導入や削除はしません。`/opt/multiviewer/` は作りません |

#### 前提条件

| 項目 | 要件 |
|---|---|
| 環境検証 | `verify-environment.sh` のソフトウェア判定が PASS していること（MTL が `/opt/multiviewer-verify/prefix` に導入済み） |
| 権限 | root（`sudo`）。hugepages の一時確保と、MTL の kernel socket に必要です |
| メモリ | hugepages として一時的に 2GiB を確保でき、[hugepages の条件](#hugepages-の条件)を満たすこと。満たさなければ、スクリプトは何も変更せず中止します |
| CPU | 2 コア以上 |

#### 実行する

リポジトリの最上位で実行します。

```bash
# 安全確認だけを先に行う場合（ビルドと安全確認のみ。hugepages も MTL も触らない）
sudo HP_PROFILE=vm PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-mtl-interlace-loopback.sh

# 本番の実行（1 分ほど）
sudo HP_PROFILE=vm bash setup/mtl-loopback/run-mtl-interlace-loopback.sh
```

次の環境変数で動作を変えられます（通常は指定不要です）。

| 変数 | 既定値 | 意味 |
|---|---|---|
| `HUGEPAGES_2M` | 1024 | 必要な 2MiB ページの空き（減らして続行はしない） |
| `HP_PROFILE` | `real` | hugepages の条件。`real`＝実機、`vm`＝検証用 VM（[hugepages の条件](#hugepages-の条件)） |
| `WARMUP_S` | 3 | 立ち上がりとして捨てる秒数 |
| `CAPTURE_S` | 10 | 記録する秒数 |
| `SHOW` | 40 | 並びを表示するフィールド数 |
| `LCORES` | （指定なし） | MTL に渡す lcore の一覧 |
| `PREFLIGHT_ONLY` | 0 | 1 にすると安全確認までで終了する |

`sudo` で環境変数を渡すときは `sudo CAPTURE_S=20 bash setup/...` のように書きます。

**hugepages が元に戻らなかった場合**（強制終了した等）は、画面とログ（`hugepages-orig.txt`）に出る元の値を使って、次のように戻してください。再起動しても元に戻ります。

```bash
echo <元の値> | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
```

#### 結果を読む

画面の最後（`report.txt` と同じ内容）に、次が表示されます。

- **受信したフィールドの並び**（先頭 40 件）：受信順に、送信側の通し番号（`counter`）、MTL が報告した `second_field`（`sf`）、送信時の第1／第2の別（`sf_img`）、`rtp_timestamp` と前のフィールドとの差（`d_rtp`）、受信間隔（`d_t`）、`st_frame.height`、`st_frame_data_height()`（`data_h`）、バッファ内のライン数（`lines`）
- **集計**：幅・高さ・バッファの大きさ、逆転や欠けの数、`rtp_timestamp` の増分、フィールドレートの実測値、MTL の統計
- **判定**：5 項目それぞれの PASS／FAIL／確認不可と、その根拠

読み方の注意：

- `st_frame.height` には **1080（全体の高さ）が入るのが MTL の仕様**です（上流 `doc/design.md` 6.6）。1 フィールドの実データの高さは `st_frame_data_height()`（= 540）で得ます。項目 1 は、バッファの大きさ（`data_size`・`buffer_size`）と中身（540 ラインすべてが同じ 1 フィールドのものか）で判定します
- `rtp_timestamp` の増分は、1501 と 1502 が交互に並ぶのが正常です（1 フィールド = 1501.5）
- kernel socket は上流で「実験的」とされるバックエンドで、送出タイミングの精度は本番（AF_XDP）と異なります。この試験で確かめているのは、MTL のフィールドの扱い（セッション層）です。受信側の取りこぼしが少しあっても、項目 3〜5 は送信側の通し番号で判定するため、結論には影響しません
- 送信が間に合わないと、MTL は次の同じ偶奇（第1／第2）の送出枠まで進めます。このとき `rtp_timestamp` の差は 1 フィールド周期の 3 倍（4504・4505）等になり、集計の「送信側の送出枠の飛び」に数えます。項目 4 は、差が 1 フィールド周期の整数倍に乗っていれば PASS とします
- 送信側が 59.94 フィールド/秒を維持できなかった場合（VM の CPU 不足等）、項目 5 は FAIL ではなく **確認不可** になります。受信側の扱いの問題と区別できないためです。その場合は、VM のほかの負荷を止めて再実行するか、対象機で確認します

終了コードは、0＝5 項目すべて PASS、1＝FAIL あり、2＝確認不可あり、3＝準備の失敗または安全確認で中止、124＝時間切れ です。

#### 報告する

結果は `/opt/multiviewer-verify/logs/loopback-YYYYMMDD-HHMMSS/` に保存されます。このディレクトリをまとめて共有してください。

| ファイル | 内容 |
|---|---|
| `report.txt` | 判定と集計（画面に表示されたもの） |
| `fields.csv` | 受信したフィールドごとの記録（`second_field`、`rtp_timestamp`、高さ、ライン数、中身の検査結果等） |
| `mtl.log` | MTL のログ（試験プログラムの出力を含む） |
| `preflight.txt` | 安全確認の結果 |
| `env.txt` | 実行環境（CPU 数、メモリ、hugepages、MTL の版等） |
| `build.log` | 試験プログラムのビルドのログ |

```bash
sudo tar -czf ~/loopback-logs.tar.gz -C /opt/multiviewer-verify/logs "$(sudo ls -t /opt/multiviewer-verify/logs | grep '^loopback-' | head -n1)"
sudo chown "$USER" ~/loopback-logs.tar.gz
```

ST 2022-7 の経路差（A 系／B 系の遅延差）の確認は、遅延を加える仕組みが必要なため、この試験の対象外です。

#### 後片付け（ループバック実測の分）

```bash
sudo rm -rf /opt/multiviewer-verify/loopback /opt/multiviewer-verify/logs/loopback-*
```

MTL は実行時に `/tmp/kahawai_lcore.lock`（空のファイル）を作ります。害はなく、残しておいて問題ありません。強制終了した場合は、MTL の共有メモリ（`ipcs -m` で見える）が残ることがありますが、次回の実行で再利用され、再起動で消えます。

### 後片付け（必要な場合のみ）

検証用の成果物はすべて `/opt/multiviewer-verify/` にあります。不要になったら削除できます。

```bash
sudo rm -rf /opt/multiviewer-verify
```

apt で導入したパッケージは、全体ログの「導入済みパッケージとバージョン」に一覧があります。本番のビルドでも同じものを使うため、通常は残しておいて問題ありません。

### 申し送り（後続ステップで使う事項）

ステップ0の検証で分かった、後続ステップの実装・本番設定に必要な事項です。

**MediaMTX のホスト候補の設定（ステップ2、`IF-RTC-07`、要件定義書 付録F-4）**

STUN/TURN を無効化する（`webrtcICEServers2: []`）と、WebRTC の接続先として広告するホスト候補を別に与えない限り、MediaMTX は起動しません（`at least one between 'webrtcIPsFromInterfaces' or 'webrtcAdditionalHosts' must be filled`）。本番設定では次のどちらかが必要です。

| 方法 | 設定 | 注意 |
|---|---|---|
| A. 制御用 NIC のアドレスを明示する | `webrtcIPsFromInterfaces: false`<br>`webrtcAdditionalHosts: ["<制御用NICのIPアドレス>"]` | 制御用 NIC の IP アドレスは WebGUI から変更できる（`FR-GUI-25`、`FR-GUI-37`）。変更時に MediaMTX の設定も追従させる必要がある |
| B. インターフェースから自動で集める | `webrtcIPsFromInterfaces: true`<br>`webrtcIPsFromInterfacesList: ["<制御用NICのインターフェース名>"]` | `webrtcIPsFromInterfacesList` を空にすると全インターフェース（メディア用 NIC を含む）のアドレスが広告される。視聴端末は制御用 NIC 経由で接続するため、制御用 NIC に限定する。NIC の役割割り当て（`FR-GUI-37`）の変更時に追従させる必要がある |

どちらを採るかはステップ2で決めます。検証スクリプトでは `webrtcAdditionalHosts: ["127.0.0.1"]` を使い、127.0.0.1 だけで確認しています。

**Hyper-V 上で MTL（DPDK）を動かす場合の注意（ステップ1以降に VM で試験する場合、追補4 で判明）**

MTL は DPDK を共有ライブラリとして使うため、初期化時に DPDK の全 PMD が読み込まれます。その中の `vdev_netvsc` は、Hyper-V 上では指定がなくても自動で動き、**IP アドレスを持たない NetVSC インターフェース**に TAP（`remote=<そのNIC>`）を被せます（DPDK v26.07 `drivers/net/vdev_netvsc/vdev_netvsc.c`）。IP アドレスを持つインターフェース（SSH の NIC 等）は対象外です。VM に IP アドレスを付けていない NetVSC インターフェースを追加した状態で MTL を動かすと、そのインターフェースが DPDK に取られます。ループバック実測のプログラムは、この条件を MTL の初期化前に確かめています（`mtl-interlace-loopback --preflight`）。物理マシン（対象機）には NetVSC インターフェースが無いため、この注意は当てはまりません。

---

## ステップ1a：受信部の中核（ST 2110 受信）

### 目的

受信部（`receiver/` の `mv-receiver`）が、SDP を正しく解釈し、ST 2110-20（インターレースはフィールド単位）と ST 2110-30 を受信できることを確かめます。受信部の構成と使い方は [receiver/README.md](receiver/README.md) を参照してください。

| 確認 | 内容 | 関係する要件 | 実施する場所 |
|---|---|---|---|
| 1 | 付録F の 4 本の SDP を正しく解釈する（A／B のグループ・source IP・ポート・フォーマット） | `FR-VID-07`、`IF-VID-06`、`IF-VID-07`、`IF-AUD-04`、`IF-AUD-05` | VM（MTL 不要） |
| 2 | GPM と BPM の両方を受信できる | `AC-VID-08` | VM |
| 3 | `ptime` が 0.12・0.125・1 のいずれでも受信できる | `AC-AUD-03` | VM |
| 4 | `ts-refclk`（ドメイン・GM）の異なる SDP を拒否しない | `AC-VID-10` | VM |
| 5 | 2 ポート受信で A 系を止めても受信が続く | `AC-VID-02`、`AC-AUD-02` | **実機のみ**（後述） |
| 6 | 対応範囲外の SDP を理由つきで拒否する | `FR-VID-03` | VM（MTL 不要） |
| 7 | 送信を止めると約 1 秒で「信号なし」になる | `FR-GUI-11` | VM |
| 追加 | SDP の `ptime` と実ストリームが食い違うとき、実ストリームを優先する | `IF-AUD-04` | VM |

### VM での確認（ループバック）

#### 方式

- ステップ0 追補4 の試験台と同じく、MTL の **kernel socket バックエンド**で `lo`（`kernel:lo`）を使い、宛先 `127.0.0.1` へユニキャストで送ります。**パケットは NIC に出ません**
- 試験台の送信部分を独立したプログラム（`setup/mtl-loopback/mtl-st2110-tx.c`）に切り出し、受信を受信部（`mv-receiver`）に置き換えました。**送信と受信は別のプロセス**です。送る内容は試験用 SDP（`receiver/tests/samples/lb-*.sdp`）で決めます。送信プログラムは、宛先が `127.0.0.0/8` かつポートが `kernel:lo` でなければ送りません
- 試験用 SDP は `a=group:DUP` で A 系／B 系を持ちますが、**VM では A 系だけを使います**（確認5 の項を参照）
- 4 つの試験（R1〜R4）を順に行います。各試験は、受信部を先に起動 → 送信を 20 秒 → 送信を止めて 4 秒待つ（信号なしの判定を見る） → 受信部を止める、の順です

| 試験 | 受信部に与える SDP | 送信 | 主に見る確認 |
|---|---|---|---|
| R1 | 映像 BPM・ドメイン55・`a=recvonly` ＋ 音声 `ptime:0.12`・ドメイン127 | 同じ SDP | 2（BPM）、3（0.12）、4、7 |
| R2 | 映像 GPM・ドメイン127（GM 全ゼロ）＋ 音声 `ptime:0.125`・ドメイン55 | 同じ SDP | 2（GPM）、3（0.125）、4、7 |
| R3 | 映像 BPM ＋ 音声 `ptime:1` | 同じ SDP | 3（1）、7 |
| R4 | 音声 `ptime:1` と記載した SDP | 実際は 125µs で送る | 追加（`IF-AUD-04`） |

#### 安全上の配慮

ステップ0 追補4 と同じです（ネットワーク設定を変更しない、MTL の初期化前に `vdev_netvsc` の安全確認を必ず通す、hugepages は一時確保だけで終了時に戻す、`nice -n 10` と時間の上限、再起動・サービス停止・パッケージ操作をしない、`/opt/multiviewer/` を作らない）。安全確認は受信部と送信プログラムのそれぞれで、MTL を初期化する前に毎回行います。ビルド物と記録はすべて `/opt/multiviewer-verify/` の下に置き、リポジトリには書きません。

2 つの MTL プロセスを同時に動かすため、lcore（CPU）の割り当ては **指定せず、MTL の共有メモリによる管理に任せます**。MTL v26.09 は DPDK 25.11 以降で `--remap-lcore-ids` を付けて EAL を初期化するため、lcore の番号を指定するとプロセスごとに番号が振り直され、MTL のプロセス間の管理と食い違うからです（`lib/src/dev/mt_dev.c`、`lib/src/mt_sch.c`）。

#### 前提条件

| 項目 | 要件 |
|---|---|
| 環境検証 | `verify-environment.sh` のソフトウェア判定が PASS していること |
| 権限 | root（`sudo`） |
| メモリ | hugepages として一時的に 2GiB を確保でき、[hugepages の条件](#hugepages-の条件)を満たすこと。満たさなければ、スクリプトは何も変更せず中止します。受信部と送信プログラムの 2 プロセスで使います |
| CPU | 4 コア以上を推奨。2 つのプロセスがそれぞれ MTL のスケジューラ用に CPU を 1 つ以上使います。足りないと `receiver.log`／`tx.log` に `no available lcore` と出ます |

#### 実行する

リポジトリの最上位で実行します。

```bash
# 確認1・確認6（MTL 不要）と安全確認だけを先に行う場合（hugepages も MTL も触らない）
sudo HP_PROFILE=vm PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-receiver-loopback.sh

# 本番の実行（4 つの試験で 3〜5 分ほど）
sudo HP_PROFILE=vm bash setup/mtl-loopback/run-receiver-loopback.sh
```

次の環境変数で動作を変えられます（通常は指定不要です）。

| 変数 | 既定値 | 意味 |
|---|---|---|
| `RUN_S` | 20 | 各試験で送信する秒数 |
| `SETTLE_S` | 4 | 送信を止めてから受信部を止めるまでの秒数 |
| `SCENARIOS` | `R1 R2 R3 R4` | 実行する試験（例 `SCENARIOS="R1"`） |
| `HUGEPAGES_2M` | 1024 | 必要な 2MiB ページの空き（減らして続行はしない） |
| `HP_PROFILE` | `real` | hugepages の条件。`real`＝実機、`vm`＝検証用 VM（[hugepages の条件](#hugepages-の条件)） |
| `PREFLIGHT_ONLY` | 0 | 1 にすると確認1・確認6・安全確認までで終了する |

hugepages が元に戻らなかった場合の戻し方は、ステップ0 追補4 と同じです。

#### 結果を読む

画面の最後（`report.txt` と同じ内容）に、確認1〜7 と追加項目の判定が出ます。各試験の詳細は `R1/judge.txt` 等にあります。ステップ1b で受信部が 4 系統になったため、映像の値は系統1 のキー（`video1.*`）で読みます。

| 判定に使う値（`R*/summary.txt`） | PASS の条件 |
|---|---|
| 映像のフィールド数・受信レート | 送信秒数 × 59.94 の 8 割以上、レートは 59.94 ±2% |
| `video1.field_lines_*`・`video1.height_full_max` | 540 ライン（`st_frame_data_height()`）、`st_frame.height` は 1080（付録F-5） |
| `video1.data_size`・`video1.linesize` | 2,592,000 バイト・4,800 バイト（付録F-5） |
| `video1.parity_errors`・`video1.rtp_grid_errors` | 0（第1／第2が RTP 時刻と整合し、RTP 時刻が 1 フィールド周期に乗る） |
| `video1.incomplete` | フィールド数の 1% 以下 |
| `audio.rate_hz` | 48,000 ±1% |
| `audio.ptime_us_used` | R1・R2・R4 は 125、R3 は 1000 |
| `audio.peak_dbfs_ch1`／`ch2` | −6.02／−12.04 dBFS（±0.5）。送信は ch ごとに振幅を変えており、先頭 2ch を正しく取り出せているかを見る |
| `*.no_signal_events`・`*.no_signal_delay_ms` | 受信中→信号なし が 1 回以上、最後にパケットを確認してから判定まで 900〜1600 ms |

`receiver.log` には受信部の出力（SDP の解釈結果、受信状態の変化、5 秒ごとの統計）がそのまま残ります。統計の「経路差」「採用割合」は、VM では 1 系統の受信のため「取得不可（1 系統のみ受信）」と出るのが正常です。

終了コードは、0＝すべて PASS（確認5 は VM では実施不可）、1＝FAIL あり、3＝準備の失敗または安全確認で中止 です。

#### 確認5 を VM で行えない理由

MTL は、受信セッションの 2 つのポート（P と R）を **MTL のポート名で** 初期化済みのポートに対応付けます（`lib/src/mt_util.c` の `mt_build_port_map`）。`kernel:lo` を P と R の両方に指定すると、2 つとも同じポートに対応付けられ、`map to same port` でセッションの作成に失敗します。`mtl_init` は同名のポートを警告だけで受け付けますが（`lib/src/mt_main.c`）、セッションの段階で通りません。lo 以外に安全に使えるインターフェースは無く（SSH の NIC 1 つ）、インターフェースの追加や設定の変更は禁止しています。このため、確認5 と ST 2022-7 の許容経路差の計測は実機で行います。

#### 報告する

結果は `/opt/multiviewer-verify/logs/receiver-loopback-YYYYMMDD-HHMMSS/` に保存されます。このディレクトリをまとめて共有してください。

| ファイル | 内容 |
|---|---|
| `report.txt` | 判定のまとめ（画面に表示されたもの） |
| `test_sdp.txt` | SDP の単体試験の結果（確認1・確認6） |
| `appf-sdp.txt` | 付録F の 4 本から取り出した値（`key=value`） |
| `check-sdp.txt`、`check-sdp/` | `mv-receiver --check-sdp` による受理・拒否と理由 |
| `R1/`〜`R4/` | 各試験の `receiver.log`・`tx.log`・`summary.txt`・`stats.jsonl`・`fields.csv`・`judge.txt`（R1 は `dump/` に 2 フィールド） |
| `preflight-*.txt` | 安全確認の結果 |
| `env.txt`、`build.log` | 実行環境、ビルドのログ |

```bash
sudo tar -czf ~/receiver-loopback-logs.tar.gz -C /opt/multiviewer-verify/logs "$(sudo ls -t /opt/multiviewer-verify/logs | grep '^receiver-loopback-' | head -n1)"
sudo chown "$USER" ~/receiver-loopback-logs.tar.gz
```

#### 後片付け（ステップ1a の VM 確認の分）

```bash
sudo rm -rf /opt/multiviewer-verify/receiver-loopback /opt/multiviewer-verify/logs/receiver-loopback-*
```

### 実機での確認（確認5 と ST 2022-7 の許容経路差）

対象機（2 ポートの 10G NIC）に、`a=group:DUP` を持つ実機の Sender（付録F の Xscend、FA-1616 等）を接続して行います。ハードウェア判定（ステップ0 の手順）が済んでいることが前提です。

`mv-receiver` は、対象機で `sudo PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-receiver-loopback.sh` を実行すると `/opt/multiviewer-verify/receiver-loopback/mv-receiver` にビルドされます（確認1・確認6 も同時に行われます）。以下の `mv-receiver` はこのパスを指します。hugepages は、`bash setup/mtl-loopback/hugepages.sh 1024` で[hugepages の条件](#hugepages-の条件)を満たすことを確かめてから、一時的に確保してください（`echo <表示された「確保後の nr」> | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages`。終わったら元の値に戻す）。

1. **Sender の SDP を対象機に保存します**（リポジトリには入れません）。保存した SDP を `mv-receiver --check-sdp --kv --video-sdp <ファイル>` で確かめ、A 系／B 系の宛先・source IP が Sender の設定どおりであることを確認します
2. **2 ポートで受信を始めます。** `<A系のIF>`／`<B系のIF>` は対象機のメディア用 NIC です。AF_XDP（本番の方式）なら `native_af_xdp:<IF>`、まず簡単に確かめるなら `kernel:<IF>` を使います

   ```bash
   sudo mv-receiver --video-sdp video.sdp --audio-sdp audio.sdp \
        --port-a native_af_xdp:<A系のIF> --port-b native_af_xdp:<B系のIF> \
        --stats-interval 1 --stats-json stats.jsonl --summary summary.txt --field-log fields.csv
   ```

   1 秒ごとの統計に、系統ごとの状態・損失、補完後の損失（`補完後=`）、経路差（B−A、ms）と許容範囲の判定、採用割合が出ます
3. **確認5：** 受信中に A 系のケーブルを抜く（またはスイッチで A 系のポートを止める）。次をすべて満たせば PASS です。抜いている間に B 系だけで受信が続いていることを、統計と `summary.txt` で確かめます
   - 映像・音声とも全体の状態が「受信中」のまま、A 系だけが「信号なし」になる
   - 映像のフィールドのレートが 59.94 のまま。抜いた瞬間を除き、欠けたフィールド（`欠け`）と補完後の損失が増えない
   - 音声のフレームが途切れない
4. **復旧：** A 系を戻し、A 系が「受信中」に戻ることを確かめます（`AC-VID-03`）
5. **経路差の記録：** 平常時の経路差（B−A の平均・最小・最大）を記録します。`stats.jsonl` の `path_diff` にも残ります。許容範囲の判定は暫定基準（1 フィールド時間 ≒ 16.7ms）で、許容経路差の実測後に見直します
6. **許容経路差の計測（付録B「早期に決めるべき事項」6）：** 遅延を加えられる環境（ネットワークエミュレータ、スイッチの機能等）で、B 系に遅延 *d* を加え、先着する A 系に損失を与えた状態で、補完後の損失（`unrecovered`）や欠けたフィールドが増え始める *d* を探します。MTL の実装から見積もった目安は、映像が約 17〜33ms（2 フィールドの枠で並べ替えるため、最悪で約 1 フィールド強）、音声は開いている 1 フレーム（既定 10ms、`--audio-frame-ms`）の残りの範囲で、最悪で 1 パケット時間程度です。この見積もりの確認が計測の目的です

終了は Ctrl+C です。結果（標準出力、`stats.jsonl`、`summary.txt`、`fields.csv`）を共有してください。

---

## ステップ1b：4 系統化と、合成部への受け渡し

### 目的

受信部（`mv-receiver`）が映像 4 系統＋音声 1 系統を同時に受信し、受信したフィールドを共有メモリで合成部へ渡せることを確かめます。合成部（ステップ2）の代わりに、合成部と同じ読み方をする検証用の受け側（`mv-ipc-consumer`）で読みます。共有メモリの取り決めと状態 JSON の形式は [receiver/README.md](receiver/README.md) を参照してください。

| 確認 | 内容 | 関係する要件 | 実施する場所 |
|---|---|---|---|
| 1 | 4 系統＋音声を受信し、系統番号が設定・ログ・統計・共有メモリで一致する | `FR-VID-01`、`FR-VID-06` | VM（性能の許す系統数で） |
| 2 | 1 系統の送信を止めても、他の系統は受信を続ける | `FR-VID-03`、`FR-PTP-07`（同じ方針） | VM |
| 3 | 止めた系統を、受け側が最後の到着から約 200ms で「保持不可」（黒＋「信号なし」）と判断する | `FR-CMP-12`、`AC-CMP-08` | VM |
| 4 | 同じ操作で、受信部の状態表示が約 1 秒で「信号なし」になる（3 とは独立） | `FR-GUI-11`、`AC-CMP-08` | VM |
| 5 | 不正な SDP が 1 つあっても、他の系統は起動する | `FR-VID-03` | VM |
| 6 | 受け側で、系統ごとに `second_field` が交互になり、`rtp_timestamp` が単調に増える | `FR-CMP-08` | VM |
| 性能 | VM で何系統まで成立するか、何で頭打ちになるか | （記録） | VM |
| — | 4 系統それぞれの ST 2022-7（2 ポート） | `FR-VID-02` | **実機のみ**（ステップ1a の確認5 と同じ理由） |

### VM での確認（ループバック）

#### 方式

- ステップ1a と同じく、MTL の **kernel socket バックエンド**で `lo`（`kernel:lo`）を使い、`127.0.0.1` へユニキャストで送ります。**パケットは NIC に出ません**。VM では A 系だけを使います
- 送信プログラム（`mtl-st2110-tx`）は最大 4 系統の映像を送れるようにしました（`--video-sdp 2:FILE` のように系統番号つき）。各ラインの先頭に通し番号・ライン番号・第1／第2の別に加えて **系統番号** を書きます。受け側はこれを読み、送信側の系統 N が共有メモリの系統 N に届いたことを画素で確かめます
- 系統ごとの試験用 SDP（宛先ポートは重ならない）: 系統1＝`lb-video-bpm-refclk55.sdp`（20000）、系統2＝`lb-video-gpm-refclk127.sdp`（20200）、系統3＝`lb-video-ch3-bpm-refclk0.sdp`（20400）、系統4＝`lb-video-ch4-gpm-refclk1.sdp`（20600）。音声は `lb-audio-ptime1.sdp`
- 各試験は、受信部を起動 → 受け側を起動 → 送信を 20 秒 → 受け側を送信終了の 2 秒前に止める → 送信終了 → 4 秒待って受信部を止める、の順です。F では、受け側は系統2 を止めた（8 秒）後も 10 秒読み続け、止めた 2.5 秒後（10.5 秒）に状態 JSON を `status-after-stop.json` に写します。実際の時刻は各試験の `timeline.txt` に残ります

| 試験 | 内容 | 主に見る確認 |
|---|---|---|
| P1・P2・P4 | 映像 1 → 2 → 4 系統＋音声。受信部・送信・受け側の CPU（プロセスごとと、スレッドごと）、MTL がセッションを載せたスケジューラ、系統ごとのレート・欠け・損失・複写の時間を記録する | 性能、1、6 |
| F | P で成立した最大の系統数（2 未満なら 2）で受信し、送信開始から 8 秒で系統2 の送信だけを止める（送信側のセッションを解放） | 2、3、4 |
| B | 系統1・2 は正しい SDP、系統3 は対応範囲外（`ng-video-rgb.sdp`）、系統4 は存在しないファイルで起動。送信は系統1・2 と音声 | 5 |

**4 系統が VM の性能で成立しなくても、実装の誤りではありません。** kernel socket はパケットごとにシステムコールを使うため、1080i59.94 の 1 系統（約 1.24Gbps、毎秒 約 13 万パケット）でも CPU を多く使います。性能の頭打ちは P の記録から読み取り、実装を VM に合わせて変えることはしません。本番は AF_XDP（`CON-HW-04`）です。

#### 安全上の配慮

ステップ1a と同じです（ネットワーク設定を変更しない、MTL の初期化前に `vdev_netvsc` の安全確認を必ず通す、hugepages は一時確保だけで終了時に戻す、`nice -n 10` と時間の上限、再起動・サービス停止・パッケージ操作をしない、`/opt/multiviewer/` を作らない、lcore を指定しない）。加えて:

- 受信部は試験中だけ `/dev/shm` に `mv-verify-video1`〜`4`・`mv-verify-audio`（合計 約 84MiB）を作り、終了時に消します（`--ipc-unlink`）。スクリプトの終了時にも、この 5 つの名前だけを消します。共有メモリの単体試験は `/dev/shm/mvtest-<pid>-*` を作り、終了時に消します。`/dev/shm` は tmpfs（メモリ上。再起動で消える）で、永続設定ではありません
- ビルド物と記録はすべて `/opt/multiviewer-verify/` の下に置き、リポジトリには書きません

#### 前提条件

| 項目 | 要件 |
|---|---|
| 環境検証 | `verify-environment.sh` のソフトウェア判定が PASS していること |
| 権限 | root（`sudo`） |
| メモリ | hugepages として一時的に 2GiB を確保でき、[hugepages の条件](#hugepages-の条件)を満たすこと。満たさなければ、スクリプトは何も変更せず中止します。`/dev/shm` に 200MiB 以上の空き |
| CPU | 4 コア以上を推奨。系統数を増やすほど受信部・送信の CPU が増えます（性能の記録の対象） |
| その他 | `python3` があれば状態 JSON を詳しく確かめます（無ければ grep で簡易に確かめます） |

#### 実行する

リポジトリの最上位で実行します。

```bash
# ビルド・単体試験・安全確認だけを先に行う場合（hugepages も MTL も触らない）
sudo HP_PROFILE=vm PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-receiver-1b-loopback.sh

# 本番の実行（P1・P2・P4・F・B の 5 試験で 4〜6 分ほど）
sudo HP_PROFILE=vm bash setup/mtl-loopback/run-receiver-1b-loopback.sh

# 確認2〜5 だけを行う場合（P を省く。P が無いと FAULT_N=auto は 4 系統になるため、2 を指定する）
sudo HP_PROFILE=vm SCENARIOS="F B" FAULT_N=2 bash setup/mtl-loopback/run-receiver-1b-loopback.sh
```

次の環境変数で動作を変えられます（通常は指定不要です）。

| 変数 | 既定値 | 意味 |
|---|---|---|
| `STAGES` | `1 2 4` | P で試す映像の系統数（例 `STAGES="1 2 3 4"`） |
| `SCENARIOS` | `P F B` | 実行する試験 |
| `FAULT_N` | `auto` | F で使う系統数（`auto` は P で成立した最大。2 未満なら 2） |
| `STOP_CH`／`STOP_AT` | 2／8 | F で止める系統と時刻（送信開始からの秒） |
| `RUN_S` | 20 | 各試験で送信する秒数（`STOP_AT`＋6 以上） |
| `SETTLE_S` | 4 | 送信を止めてから受信部を止めるまでの秒数 |
| `AUDIO_SDP_NAME` | `lb-audio-ptime1.sdp` | 音声の SDP（例 `lb-audio-ptime0125.sdp`） |
| `HUGEPAGES_2M`／`HP_PROFILE` | 1024／`real` | 必要な 2MiB ページの空きと、[hugepages の条件](#hugepages-の条件)（検証用 VM では `vm`） |
| `PREFLIGHT_ONLY` | 0 | 1 にするとビルド・単体試験・安全確認までで終了する |

#### 結果を読む

画面の最後（`report.txt` と同じ内容）に、確認1〜6 の判定と性能の記録が出ます。各試験の詳細は `P1/judge.txt`、`F/judge.txt`、`B/judge.txt` 等にあります。

| 確認 | 判定に使う値 | PASS の条件 |
|---|---|---|
| 1 | `P<n>/channels.txt`（受信部の `summary.txt`・`receiver.log`・`stats.jsonl`・`status-running.json`、受け側の `consumer.txt`、送信の `tx.log`） | 系統 N について、設定した SDP・宛先ポート、ログの「映像 系統N: 受信を有効化（SDP 名、…）」、summary の `videoN.*`、stats.jsonl の `"channel":N`、状態 JSON の `video[N-1]`（`channel`＝N、`ipc.object`＝`/mv-verify-videoN`）、共有メモリのヘッダとスロットの系統番号、送信側が画素に書いた系統番号がすべて一致 |
| 2 | `F/consumer.txt` の止めていない系統と音声、`F/summary.txt` | 受け側で「保持不可」が 0 回、最後のタイルが `picture`、到着レート 59.94 ±2%。受信部でもフィールド数・レート・欠けが P と同じ基準。音声も受信部・受け側とも P と同じ基準 |
| 3 | `F/consumer.txt` の `ch2.stale_events`・`ch2.stale_delay_ms_last`・`ch2.tile_final` | 1 回、最後の到着から 200〜221.7ms で判断（`AC-CMP-08` の出力 1 周期 16.7ms の幅に、受け側の周期の揺れ 5ms を加えた。受け側は 59.94Hz で動くため、200ms を超えた最初の周期で判断するのが正常）、最後のタイルが `nosignal` |
| 4 | `F/consumer.txt` の `ch2.sig_nosignal_delay_ms_last`、`F/summary.txt` の `video2.no_signal_delay_ms`、`F/status-after-stop.json` | 受信部の状態表示が最後の到着から 900〜1600ms で「信号なし」、3 より後。止めた 2.5 秒後の状態 JSON で系統2 が `no_signal`、他が `receiving` |
| 5 | `B/summary.txt`、`B/consumer.txt`、`B/status-running.json`、`B/receiver.log` | 受信部が起動し、系統1・2 と音声が受信。系統3・4 は `config_state=rejected` と理由、受け側のタイルも `rejected`。受信部が自分で書いた `receiver.result` が 2（拒否した SDP がある）で、ログの「結果:」の行と食い違わないこと。終了コードは参考（下記） |
| 6 | P の最大の段の `consumer.txt` の `chN.parity_errors`・`chN.rtp_backwards`・`chN.rtp_grid_errors` | すべて 0 |
| 性能 | 各段の `judge.txt`、`cpu.txt`、`cpu-threads.txt`、`mtl-sch-receiver.txt`、`summary.txt` | 系統ごとに受信レート 59.94 ±2%、欠けたフィールドが 1% 以下、並びの乱れなし、受け側でも同様。成立した最大の系統数を記録する |

確認3・4 は、**観測できる時間がなかった場合は FAIL ではなく「観測できず」** と、理由とともに表示します（例: 受け側の終了時点で、止めた系統の最後の到着から 200ms 経っていない／`status-after-stop.json` の内容が停止の 1.5 秒後より前に書かれたもの）。判定に使う「受け側の終了時点での最後の到着からの経過」は、受け側の `ch2.last_arrival_age_at_end_ms` です。

**受信部の終了コードについて。** 受信部は `timeout` を通して起動し、SIGTERM で止めます。`timeout` の実装によっては、外から止めたときに受信部の終了コードではなく 124（時間切れ）を返すため（1b の初回の検証で発生）、`--preserve-status` が使える場合は付けたうえで、判定は受信部が自分で書いた値で行います。`env.txt` に `timeout` の版と `--preserve-status` を使ったかが、各試験の `timeline.txt` に終了コードと停止にかかった秒数が残ります。

**性能の頭打ちの読み方。** 段が FAIL のとき、`judge.txt` の次の値を見ます。

| 値 | 意味 |
|---|---|
| 全体の使用率（`cpu.system_busy_pct`）が 90% 前後 | CPU の飽和。受信部・送信の CPU（1 CPU＝100%）のどちらが多いかも見る |
| スレッドごとの CPU（`cpu-threads.txt`）と、MTL のスケジューラへの割り当て（`mtl-sch-receiver.txt`。MTL のログの `succ on sch N`） | 1 本のスレッドが 100% に張り付き、全系統がその 1 つのスケジューラに載っていれば、そのスケジューラ（lcore に固定された 1 本のスレッド）が頭打ちの箇所。**MTL のスケジューラは既定でビジーポーリングするため、負荷が低くても 100% 近くに見えます。** 頭打ちかどうかはレートの不足とあわせて判断します |
| 受信部の「パケット損失」（`videoN.mtl.a.lost`）が増える | kernel socket の受信が間に合わずパケットを落としている（受信側の CPU 不足） |
| 送信の `tx.videoN.frames_sent` が 送信秒数 × 59.94 に届かない | 送信側が間に合っていない（受信部の問題ではない） |
| 受信部の「MTL の取り出し失敗」（`videoN.mtl.slot_get_frame_fail`）が増える | 受信スレッドがフィールドを取り出すのが遅れている |
| 受け側の「取り出しが間に合わず読めず」（`chN.seq_gaps`）、周期の遅れ（`consumer.tick_late_max_ms`） | 受け側の CPU 不足（受信部の問題ではない） |
| 複写の時間（`videoN.ipc.copy_ms_avg／max`） | 共有メモリへの 1 回の複写の重さ（1 フィールド 2.6MB）。最大だけが大きいときは、複写の途中でスレッドが CPU を奪われた時間を含む（壁時計で測っているため）。1 枚ごとの値は記録していないため、`stall-analysis.txt`（到着の途切れの時刻と、5 秒ごとの複写の最大値・MTL の取り出し失敗の推移）と、`cpu.txt` のページフォルト・直接回収・compaction の停止・steal で、いつ・何で止まったかを見る。全系統で同じ時刻に途切れていればプロセス全体（または VM）が止まった、1 系統だけならそのスレッドが CPU を待った |

`receiver.log` には受信部の出力（系統の一覧、出来事、5 秒ごとの系統別の統計）、`consumer-events.txt` には受け側が見たタイルの判断と状態表示の変化が時刻つきで残ります。経路差・採用割合は、VM では 1 系統の受信のため「取得不可」が正常です。

終了コードは、0＝確認1〜6 と単体試験がすべて PASS、1＝FAIL または「観測できず」あり、3＝準備の失敗または安全確認で中止 です。性能で 4 系統が成立しないことは FAIL に数えません。

#### 報告する

結果は `/opt/multiviewer-verify/logs/receiver-1b-YYYYMMDD-HHMMSS/` に保存されます。このディレクトリをまとめて共有してください。

| ファイル | 内容 |
|---|---|
| `report.txt` | 判定のまとめと性能の記録（画面に表示されたもの） |
| `test_sdp.txt`、`test_admit.txt`、`test_ipc.txt` | 単体試験の結果 |
| `check-sdp-4ch.txt` | 4 系統＋音声の SDP の解釈と系統の一覧 |
| `P1/`、`P2/`、`P4/`、`F/`、`B/` | 各試験の `receiver.log`・`tx.log`・`consumer.log`・`consumer-events.txt`・`summary.txt`・`consumer.txt`・`status.json`（最後）・`status-running.json`・`stats.jsonl`・`fields.csv`・`consumer-fields.csv`・`cpu.txt`・`cpu-threads.txt`・`mtl-sch-receiver.txt`・`mtl-sch-tx.txt`・`stall-analysis.txt`・`timeline.txt`・`judge.txt`・`command-*.txt`（F は `status-after-stop.json`、P の最大の段は `channels.txt`）。状態 JSON の写しは、受信部が書いた時刻（mtime）を保ったまま写します |
| `preflight-*.txt`、`env.txt`、`build.log` | 安全確認の結果、実行環境、ビルドのログ |

```bash
sudo tar -czf ~/receiver-1b-logs.tar.gz -C /opt/multiviewer-verify/logs "$(sudo ls -t /opt/multiviewer-verify/logs | grep '^receiver-1b-' | head -n1)"
sudo chown "$USER" ~/receiver-1b-logs.tar.gz
```

#### 後片付け（ステップ1b の VM 確認の分）

```bash
sudo rm -rf /opt/multiviewer-verify/receiver-1b /opt/multiviewer-verify/logs/receiver-1b-*
ls /dev/shm | grep '^mv-verify-\|^mvtest-'   # 何も出なければ共有メモリは残っていない
```

### 実機での確認（4 系統の ST 2022-7、本番の性能）

対象機（2 ポートの 10G NIC）に、`a=group:DUP` を持つ実機の Sender を 4 系統ぶん接続して行います。ハードウェア判定（ステップ0）とステップ1a の実機での確認が済んでいることが前提です。`mv-receiver` と `mv-ipc-consumer` は、対象機で `sudo PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-receiver-1b-loopback.sh` を実行すると `/opt/multiviewer-verify/receiver-1b/` にビルドされます。hugepages はステップ1a の実機での確認と同じく、[hugepages の条件](#hugepages-の条件)を確かめてから一時的に確保してください。

1. 4 本の SDP を `mv-receiver --check-sdp --video1-sdp … --video4-sdp …` で確かめ、系統の一覧に番号どおりに出ることを確認します
2. 2 ポートで受信を始め、別の端末で受け側を動かします

   ```bash
   sudo mv-receiver --video1-sdp cam1.sdp --video2-sdp cam2.sdp --video3-sdp cam3.sdp --video4-sdp cam4.sdp \
        --audio-sdp audio.sdp --port-a native_af_xdp:<A系のIF> --port-b native_af_xdp:<B系のIF> \
        --ipc-prefix mv-verify --ipc-unlink --status-json status.json \
        --stats-interval 1 --stats-json stats.jsonl --summary summary.txt
   sudo mv-ipc-consumer --prefix mv-verify --summary consumer.txt --events consumer-events.txt   # Ctrl+C で止める
   ```
3. 4 系統すべてが「受信中」、受け側の各系統の到着レートが 59.94、並びの乱れが 0 であることを確かめます（実機の Sender は画素に系統番号を書かないため、`tag_*` は数えられません。系統番号は Sender ごとに 1 本ずつ止めて、止めた系統の番号だけが変わることで確かめます）
4. 1 系統ずつ A 系のケーブルを抜き、その系統が B 系だけで受信を続けること（ステップ1a の確認5 と同じ基準）、他の系統に影響しないことを確かめます
5. 1 つの Sender を止め（または両系を抜き）、受け側の `consumer-events.txt` で約 200ms 後に「保持不可」、約 1 秒後に受信部の状態表示が「信号なし」になることを確かめます（確認3・4 の実機版）
6. CPU の使用率（`top -H` 等）と、系統ごとの損失・欠け・複写の時間を記録します

結果（標準出力、`status.json`、`stats.jsonl`、`summary.txt`、`consumer.txt`、`consumer-events.txt`）を共有してください。

## ステップ1c：MTL のスケジューラの分割

### 目的

ステップ1b では、映像 4 系統と音声が MTL の 1 つのスケジューラ（CPU 1 に固定された 1 本のスレッド）に載り、4 系統は 45.1〜48.5 フィールド/秒にとどまりました（要件定義書 付録F-7）。受信部に、スケジューラ 1 つあたりの帯域枠（`data-quota-mbs-per-sch`）と lcore を指定できるようにしたので、スケジューラを分けると 4 系統が成立するか、成立する最小の構成はどれかを VM で確かめます（付録B「早期に決めるべき事項」7）。**最適な CPU の割り振りはステップ2で決めます。** ここで確かめるのは「指定できる」「結果がログで見える」までです。設定のしかたは [receiver/README.md](receiver/README.md) の「MTL のスケジューラ」を参照してください。

| 確認 | 内容 | 判定に使う値 |
|---|---|---|
| 1 | 映像 4 系統＋音声で、4 系統とも 59.940 フィールド/秒（欠け 1% 以下、並びの乱れなし） | ステップ1b の性能（P）と同じ基準（受信部と受け側） |
| 2 | スケジューラが複数作られ、系統が分散している | summary の `videoN.mtl.sch`・`mtl.schK.*`、MTL のログ `st20_rx_create_with_mask, succ on sch N` |
| 3 | どのスレッドも飽和していない | MTL の `cpu busy` が 95 以下、カーネルのソケットの drops と `RcvbufErrors` が 0、スケジューラ以外の受信部のスレッドと受け側が 90% 未満（下記） |
| 記録 | 実行中の hugepages と通常のメモリの使用量（どの段階で何が増えたか） | `memory.csv`、`memory-summary.txt`（記録のみ。確保する前の判定は[hugepages の条件](#hugepages-の条件)） |

#### 3 の「飽和」をどう判断するか

**MTL のスケジューラのスレッドは、負荷にかかわらず CPU 使用率が 100% 前後に見えます。** ビジーポーリング（仕事が無くても回り続ける）のためで、1b でも 1 系統（成立）で 101.5%、4 系統（不成立）で 102.0% と、ほとんど差がありません。そこで、スレッドの CPU 使用率は記録として残し、判定には次を使います。

| 値 | 内容 |
|---|---|
| MTL の `cpu busy` | MTL 自身が 10 秒ごとに出す `RX_VIDEO_SESSION(sch,session): … cpu busy X`。スケジューラの 1 周の平均時間 ÷（その系統のパケット間隔 × 3）× 100。MTL はこれが 95 を超えたセッションを「忙しい」とみなします（`lib/src/st2110/st_rx_video_session.h` の `rx_video_session_is_cpu_busy`） |
| カーネルのソケットの drops | kernel socket では、スケジューラが `recvfrom` で取り出すのが間に合わないと、ソケットの受信バッファがあふれてカーネルがパケットを捨てます（MTL のソースの注記でも、過負荷の痕跡は `UdpRcvbufErrors` とパケットの損失に出るとされています）。受信部のソケットの `/proc/net/udp` の drops と、`/proc/net/snmp` の `RcvbufErrors` の、計測時間中の増分を見ます |
| アプリのスレッド | 受信部のスケジューラ以外のスレッド（映像・音声の受信スレッドと監視。CPU には固定されない）と、受け側の CPU 使用率 |

### VM での確認（ループバック）

#### 方式

- ステップ1b の検証スクリプトに試験 **S** を加えました（`SCENARIOS=S`）。仕組み（kernel socket、`lo`、試験用 SDP、受け側）は 1b と同じです
- 映像 4 系統＋音声を、受信部のスケジューラの数を変えて受けます。各構成 30 秒です
- **受信部と送信プログラムの CPU を分けて指定します。** VM（6 CPU）では、MTL を使う送信プログラムも同じ CPU で動くためです
  - 受信部: `--lcores`（CPU 1〜s。CPU 0 は DPDK の main lcore（EAL の初期化用）で、スケジューラは載らない）。固定されるのはスケジューラのスレッドだけで、受信部の受信スレッド・監視は固定されません（MTL は `rte_eal_init` を別スレッドで呼ぶため、受信部のスレッドの CPU の範囲は変わらない）
  - 送信: `--cpus`（そのプロセスの CPU を限定し、MTL のスケジューラを lcore ではなく普通のスレッドで動かす）。MTL はプロセス間の lcore の使用中を、DPDK が振り直した lcore の番号で記録するため、2 つのプロセスがそれぞれ lcore を指定すると正しく避けられません。送信を lcore に載せなければ、この取り合いは起きません
- **送信もスケジューラ 2 つ（2 系統ずつ）に分けます。** ループバックでは、送信側の `sendto` の中で受け取り側のカーネルの処理（受信バッファへの格納まで）も同じ CPU で行われます。1b の 4 系統では送信も 1 本のスケジューラで 4 系統分を担っていたため、頭打ちが受信部だけによるものかは切り分けられていません。送信が 59.94/s を出せなかった構成は、受信部の判定にならないため「判定できず」とします

既定の構成（CPU の数から自動で決めます。6 CPU の場合）:

| 構成 | 受信部の帯域枠 | 受信部の lcore（スケジューラの CPU） | 送信の CPU | 送信の帯域枠 | ねらい |
|---|---|---|---|---|---|
| s1 | MTL の既定（31,068 Mbps） | 1 | 4,5 | 1300 | 分割しない基準。送信だけを分けて、1b の頭打ちが受信部か送信かを切り分ける |
| s2 | 2600 | 1-2 | 4,5 | 1300 | 1 つのスケジューラに 2 系統（スケジューラ 2 個） |
| s4 | 1300 | 1-4 | 0,5 | 1300 | 1 つのスケジューラに 1 系統（スケジューラ 4 個）。6 CPU すべてでビジーポーリングのスレッドが動くため、受信スレッド・監視・受け側・OS はそれらと CPU を分け合う（VM では余裕のない構成） |

帯域枠の根拠（受信部）: 1080i59.94 10bit の 1 系統の枠は 1,294 Mbps（1 ポート）。音声の枠は「帯域枠 ÷ 1000」。2600 は 2 系統（2,588）＋音声（2）、1300 は 1 系統（1,294）＋音声（1）が入る値です。4 系統を 3 つに均等に分けることはできないため、3 は試しません。

> **送信の帯域枠はステップ1d で訂正しました（2600 → 1300）。** ステップ1c の実行時は送信も 2600 を指定していましたが、MTL の送信は 1080i の 1 系統を 647 Mbps と数えるため（受信の半分。下の「ステップ1d」の作業A）、4 系統（2,588）＋音声（8）が 1 つのスケジューラに収まり、送信は 1 本のままでした（付録F-10 の「送信側は 1 スレッド」）。表の値は訂正後のものです。

#### 安全上の配慮

ステップ1b と同じです（ネットワーク設定を変更しない、`vdev_netvsc` の安全確認を必ず通す、hugepages は一時確保だけで終了時に戻す（永続設定に書かない）、`nice -n 10` と時間の上限、再起動・サービス停止・パッケージ操作をしない、`/opt/multiviewer/` を作らない）。加えて:

- lcore の指定は、検証のための受信部への引数だけです。送信の `--cpus` は送信プログラム自身の CPU の割り当て（`sched_setaffinity`）を変えるだけで、システムの設定には触れません
- メモリの記録は `/proc` と `df` を読むだけです

#### 実行する

```bash
cd ~/multi_viewer && git pull                                            # 正式な更新の手順。開発中は方法B で転送し、cd ~/multi_viewer-dev とする
sudo HP_PROFILE=vm PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-receiver-1b-loopback.sh  # ビルド・単体試験・安全確認だけ
sudo HP_PROFILE=vm SCENARIOS=S bash setup/mtl-loopback/run-receiver-1b-loopback.sh       # 試験 S（3 構成で 4〜5 分ほど）
```

| 変数 | 既定値 | 意味 |
|---|---|---|
| `SPLITS` | `1 2 4` | 試す受信部のスケジューラの数（1・2・4 のみ） |
| `SPLIT_RUN_S` | 30 | 各構成で送信する秒数（15 以上。MTL の統計は 10 秒ごと） |
| `PLANS` | （空＝自動） | 構成を直接指定する。空白で区切り、1 つを「名前:受信部の帯域枠:受信部の lcore:送信の CPU:送信の帯域枠」で書く（帯域枠 0＝MTL の既定）。例 `PLANS="s2:2600:1-2:4,5:1300 s2b:2600:1-2:3-5:1300"` |
| `HUGEPAGES_2M`／`HP_PROFILE` | 1024／`real` | 必要な 2MiB ページの空きと、[hugepages の条件](#hugepages-の条件)（検証用 VM では `vm`） |

#### 結果を読む

画面の最後（`report.txt` と同じ内容）に、構成ごとの結果（成立／不成立／判定できず）と 3 点の判定、**S の判定と成立した最小の構成**、メモリの段階ごとの要約が出ます。構成ごとの詳細は `S-s1/`、`S-s2/`、`S-s4/` の `judge.txt` と `split-summary.txt` にあります。

| 構成の結果 | 意味 |
|---|---|
| 成立 | 1・3 が PASS、2 が PASS（分割しない s1 は「対象外」） |
| 不成立 | 1〜3 のどれかが FAIL（理由を表示） |
| 判定できず | 送信が 59.94/s を出せず、受信部の 1 が FAIL（送信側の不足） |

S の判定は、分割した構成（2・4）でスケジューラが分散し（2 が PASS）、かつ成立した構成が 1 つ以上あれば PASS です。成立した構成のうち、映像が載ったスケジューラの数が最も少ないものを「成立した最小の構成」とします。**s1（分割しない）が成立した場合は、1b の頭打ちは送信側によるもので、VM では受信部の分割が要らなかったことを意味します**（その場合も、分割した構成が成立するかと、スケジューラが分散するかは確かめます）。

| 見る値 | 場所 |
|---|---|
| スケジューラの数、系統の割り当て、スレッドの CPU | `split-summary.txt` の 2、`receiver.log` の「MTL のスケジューラの配置」、`mtl-sch-receiver.txt`（MTL のログ `sch_request`・`succ on sch`・`sch_start` と、受信部の報告） |
| MTL の `cpu busy`、スケジューラの 1 周の平均時間（`avg loop`） | `mtl-stat-receiver.txt`、`mtl-sch-receiver.txt` |
| ソケットの drops、`RcvbufErrors` | `udp.txt`（ソケットごとの受信キューと drops も） |
| スレッドごとの CPU（参考） | `cpu-threads.txt` |
| 送信のレートとスケジューラ | `tx.log`（`tx.videoN.frames_sent`、「送信側の MTL のスケジューラ」）、`mtl-stat-tx.txt`、`mtl-sch-tx.txt` |
| メモリ | `memory-summary.txt`（段階ごとの MemAvailable、hugepages の確保と使用、受信部・送信・受け側の RSS と hugepages、`/dev/shm`）、`memory.csv`（1 秒ごと） |

終了コードは、0＝単体試験と S が PASS、1＝FAIL または「判定できず」、3＝準備の失敗または安全確認で中止 です。

#### 報告する

結果は `/opt/multiviewer-verify/logs/receiver-1c-YYYYMMDD-HHMMSS/` に保存されます。

```bash
sudo tar -czf ~/receiver-1c-logs.tar.gz -C /opt/multiviewer-verify/logs "$(sudo ls -t /opt/multiviewer-verify/logs | grep '^receiver-1c-' | head -n1)"
sudo chown "$USER" ~/receiver-1c-logs.tar.gz
```

#### 後片付け（ステップ1c の VM 確認の分）

```bash
sudo rm -rf /opt/multiviewer-verify/logs/receiver-1c-*
ls /dev/shm | grep '^mv-verify-\|^mvtest-'   # 何も出なければ共有メモリは残っていない
```

ビルド物は 1b と同じ `/opt/multiviewer-verify/receiver-1b/` にあります（1b の後片付けで消えます）。


---

## ステップ1d：検証用の送信側の分割と、合成部への試験入力

### 目的

ステップ1c で、VM で 4 系統が 59.940/s に届かない原因は受信部ではなく、検証用の送信プログラム（`mtl-st2110-tx`）であることが分かりました（要件定義書 付録F-10）。ステップ1d では次の 2 つを行います。**受信部（製品）は変更しません。**

| 作業 | 内容 | 付録F-10 の方法 |
|---|---|---|
| A・B | 送信プログラムを MTL のスケジューラ 2 つに分けて 4 系統を 59.940/s で送り、受信部を測る（試験 T） | ① 送信側の分割 |
| C | 合成部への試験入力 `shm-feeder`（共有メモリに試験パターンを 59.94Hz で書く。MTL もネットワークも使わない） | ② 合成部への直接入力（ステップ2 で使う） |
| D | 符号化の判断材料を env.txt に記録する（`/dev/dri`、`vainfo`、ffmpeg のエンコーダ、`scaling_governor`。確認だけ） | ― |

あわせて、検証スクリプトの hugepages の確保に `NFR-DEP-12` の上限・下限の確認を入れました（今の条件は下の[hugepages の条件](#hugepages-の条件)）。

### 作業A：送信プログラムがスケジューラを 1 つしか作らなかった原因

ステップ1c の s1・s2 では、送信に `--cpus 2,3 --data-quota-mbs-per-sch 2600` を渡していましたが、送信のスケジューラは 1 本（`mtl_sch_0`、CPU 101%）でした。受信部は同じ帯域枠で 2 本に分かれていました。

**原因（MTL v26.09 のソースで確認）:** MTL は送信と受信で、1080i の 1 系統の帯域を違う値で数えます。

| | 呼び出し | 1080i59.94 10bit の 1 系統 |
|---|---|---|
| 受信 | `st20_rx_create_with_mask` が高さ 1080 のまま `st20_get_bandwidth_bps(…, interlaced)` を呼ぶ。関数の中で interlace なら半分 | 1,294 Mbps |
| 送信 | `st20_tx_create`（`lib/src/st2110/st_tx_video_session.c`）が `height = interlaced ? height >> 1 : height` で半分にしてから同じ関数を呼び、関数の中でもう一度半分 | **647 Mbps** |

送信の音声の枠は「帯域枠 ÷ 300」（`tx_audio_sessions_max_per_sch` の既定）です。スケジューラの選び方（`mt_sch_get_by_socket`）は「作成した順に、合計＋帯域が帯域枠以下の最初のスケジューラ。無ければ新しく作る」です。したがって送信の帯域枠 2600 では、4 系統（647 × 4 ＝ 2,588）＋音声（2600 ÷ 300 ＝ 8）＝ 2,596 が 1 つに収まり、2 本目は作られません。`--cpus`（スレッドで動かす指定）はスケジューラの数に関係しません。`--data-quota-mbs-per-sch` は `mtl_init_params.data_quota_mbs_per_sch` に渡っていました。

**修正:** 送信の帯域枠を **1300** にします（系統1・2 と音声で 647 × 2 ＋ 4 ＝ 1,298、系統3・4 で 1,294）。送信プログラムは、MTL と同じ計算で求めた系統ごとの帯域、帯域枠からの予想、実際に載ったスケジューラを `tx.log` に出すようにしました（「送信のスケジューラ」の行）。

ステップ1c の記録で確かめるには、`S-s1/mtl-sch-tx.txt` に MTL のログ `mt_sch_add_quota(0:0), quota 647 total now …` が出ているはずです（`grep 'quota 647' …/S-s1/tx.log`）。

> この送信と受信の食い違いは MTL（上流）のものです。MTL は変更しません（`CON-SW-06`）。本番は送信側が外部の機器で、MTL を使うのは受信部だけなので、本番には影響しません。

### VM での確認（試験 T、ループバック）

#### 方式

- 検証スクリプトに試験 **T** を加えました（`SCENARIOS=T`）。仕組みはステップ1c の S と同じです（映像 4 系統＋音声、各 30 秒、送信は `--cpus`（スレッド）、受信部は `--lcores`）
- **4 vCPU に収まる構成だけで測ります。** スケジューラはビジーポーリングで CPU を 1 つずつ占有します

| 構成 | 受信部の帯域枠 | 受信部の lcore | 送信の CPU | 送信の帯域枠 | ビジーポーリングのスレッド | 扱い |
|---|---|---|---|---|---|---|
| t1 | MTL の既定 | 1 | 2,3 | 1300 | 3 本（CPU 1・2・3）。CPU 0 に受信部の受信スレッド・受け側・OS | **主（T の判定に使う）** |
| t2 | 2600 | 1-2 | 0,3 | 1300 | 4 本（4 CPU すべて） | 参考 |
| t2x | 2600 | 1-2 | 2,3 | 1300 | 4 本（CPU 2 に受信部と送信のスケジューラが重なる） | 依頼の表どおりの組み合わせ。既定では行わない（`T_PLANS="t1 t2 t2x"` で行う） |

t2 の送信の CPU を「0,3」にしたのは、依頼の表（受信部 lcore 1-2、送信 CPU 2,3）では CPU 2 に受信部のスケジューラ（固定）と送信のスケジューラが重なり、「4 本で 4 CPU」にならないためです。

#### 判定

見る 3 点と基準はステップ1c の S と同じです（1. 4 系統とも 59.940/s ±2%、欠け 1% 以下、並びの乱れなし　2. スケジューラの分散（受信部の帯域枠が MTL の既定の t1 は対象外）　3. 飽和なし（MTL の `cpu busy` ≤ 95、ソケットの drops と `RcvbufErrors` が 0、スケジューラ以外のスレッドと受け側が 90% 未満））。スケジューラのスレッドの CPU 使用率は判定に使いません。

| 構成の結果 | 意味 |
|---|---|
| 成立 | 1・3 が PASS、2 が PASS か対象外 |
| 測定不能 | 成立せず、VM の CPU が尽きていた（計測時間中の全体の使用率が 97% 以上、または steal が 2% 以上）。4 vCPU に収まらず、受信部の性能を測れていない |
| 判定できず | 送信が 59.94/s を出せず、1 が FAIL（送信側の不足） |
| 不成立 | 上のいずれでもなく、1〜3 のどれかが FAIL |

**T の判定は t1 の結果です**（成立なら PASS）。t1 が成立すれば、VM では受信部の分割は要りません（分割の機能は、実機の ST 2022-7 で負荷が倍になる場合のために残します）。あわせて「作業A（送信が 2 つのスケジューラに分かれる）」を全構成で判定します（`tx.log` の `tx.sch_video_count=2`）。

#### 実行する

```bash
cd ~/multi_viewer && git pull                                            # 正式な更新の手順。開発中は方法B で転送し、cd ~/multi_viewer-dev とする
sudo HP_PROFILE=vm PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-receiver-1b-loopback.sh  # ビルド・単体試験・安全確認だけ（hugepages の判断も表示）
sudo HP_PROFILE=vm SCENARIOS=T bash setup/mtl-loopback/run-receiver-1b-loopback.sh       # 試験 T（t1・t2 で 2〜3 分ほど）
```

| 変数 | 既定値 | 意味 |
|---|---|---|
| `T_PLANS` | `t1 t2` | 試す構成。`t1`・`t2`・`t2x` の名前か、「名前:受信部の帯域枠:受信部の lcore:送信の CPU:送信の帯域枠」。最初の構成で判定する。例 `T_PLANS="t1"`（t1 だけ） |
| `SPLIT_RUN_S` | 30 | 各構成で送信する秒数 |
| `HUGEPAGES_2M`／`HP_PROFILE` | 1024／`real` | 必要な 2MiB ページの空きと、[hugepages の条件](#hugepages-の条件)（検証用 VM では `vm`） |

#### 結果を読む

画面の最後（`report.txt`）に、構成ごとの 3 点、送信のレートとスケジューラ、**VM の CPU（全体の使用率と steal）**、T の判定、作業A の判定が出ます。構成ごとの詳細は `T-t1/`、`T-t2/` の `split-summary.txt`・`judge.txt` です。見る値の場所はステップ1c と同じで、加えて `tx.log` の「送信のスケジューラ（映像）: 実際 N 個（系統1→sch 0／647 Mbps …）」「送信のスケジューラの予想」です。

終了コードは、0＝単体試験・T・作業A が PASS、1＝FAIL・判定できず・測定不能、3＝準備の失敗・安全確認・`NFR-DEP-12` で中止 です。

#### 報告する

```bash
sudo tar -czf ~/receiver-1d-logs.tar.gz -C /opt/multiviewer-verify/logs "$(sudo ls -t /opt/multiviewer-verify/logs | grep '^receiver-1d-' | head -n1)"
sudo chown "$USER" ~/receiver-1d-logs.tar.gz
```

### 合成部への試験入力 shm-feeder（作業C）

`receiver/tests/shm-feeder.c`（検証専用。製品・systemd のユニットには含めません）。受信部の代わりに、受け渡しの共有メモリへ試験用のフィールドと音声を書きます。**受信部と同じ `receiver/src/mv_ipc.h`・`mv_ipc.c` を使い**、名前・スロット 4 つ・見出し・seqlock・epoch・heartbeat・状態の値を複製していません。詳しくは [receiver/README.md](receiver/README.md) の「shm-feeder」を参照してください。

| 項目 | 内容 |
|---|---|
| 共有メモリ | `/<prefix>-video1〜4`、`/<prefix>-audio`（受信部と同じく 5 つすべてを作る）。系統ごとに書く／書かないを選べる（`--channels`、`--audio`） |
| 映像 | 1080i59.94 の 1 フィールド（1920×540、linesize 4,800、2,592,000 バイト）。BPM／GPM は再現しない |
| 時刻 | 59.940 フィールド/秒。`CLOCK_MONOTONIC` の絶対時刻で待つ。k 番目の時刻を k × 1001/60000 秒として整数（ns）で計算する（丸めが累積しない） |
| 並び | `rtp_timestamp` は 1501／1502 を交互に足す。`second_field` は交互 |
| 画素の印 | 送信プログラムと同じ（各ラインの先頭に "MVTX"、通し番号、ライン番号、第2なら 1、系統番号）。系統ごとに色を変え、白い縦棒を動かす（`--bar off` で無し） |
| 音声 | 48kHz・2ch、10ms ごと。ch1 1 kHz −6.02 dBFS、ch2 2 kHz −12.04 dBFS（1b と同じ） |
| 停止 | `--stop CH@SEC`（CH は 1〜4、`a`＝音声）で書き込みだけを止める（heartbeat と「有効」はそのまま）。1 秒後に受信状態を「信号なし」にする（FR-CMP-12 の 200ms、FR-GUI-11 の 1 秒の確認用）。`--resume CH@SEC` で再開 |
| 負荷 | 複写（memcpy）だけ。ビジーポーリングしない |
| 安全 | 同じ名前の共有メモリを、動いている別のプロセス（受信部など）が書いていれば何もせずに終わる |

#### 単体試験

```bash
sudo bash receiver/tests/run-shm-feeder-test.sh                  # 試験1（30 秒）と試験2（停止、約 14 秒）
sudo PREFLIGHT_ONLY=1 bash receiver/tests/run-shm-feeder-test.sh # ビルドだけ
```

MTL もネットワークも hugepages も使いません。ビルド物は `/opt/multiviewer-verify/receiver-1d/`、共有メモリは試験中だけ `/dev/shm/mv-feeder-test-*` です。

| 判定 | 内容 |
|---|---|
| 映像 | ステップ1b の受け側（`mv-ipc-consumer`）で読み、4 系統とも 59.940/s（±0.1%）、欠け 0、系統番号の一致（名前・ヘッダ・スロット・画素）、並びの乱れ 0、rtp の逆行 0（周期外れ 0）、形式 |
| 音声 | 48kHz・2ch、ピーク −6.02／−12.04 dBFS（±0.1）、rtp の飛び 0 |
| CPU | shm-feeder が映像 4 系統＋音声で 1 CPU 未満（`getrusage` と `/proc` の両方） |
| 停止 | 系統2 と音声を 6 秒で止め、受け側が 200〜240ms で「保持不可」、shm-feeder が 1000〜1100ms で「信号なし」、他の系統は 59.940/s のまま |

結果は `/opt/multiviewer-verify/logs/shm-feeder-YYYYMMDD-HHMMSS/report.txt` です。

```bash
sudo tar -czf ~/shm-feeder-logs.tar.gz -C /opt/multiviewer-verify/logs "$(sudo ls -t /opt/multiviewer-verify/logs | grep '^shm-feeder-' | head -n1)"
sudo chown "$USER" ~/shm-feeder-logs.tar.gz
```

### hugepages の条件

3 本の検証スクリプトは、hugepages を確保する前に次の条件を判定します。最初（ビルドやファイルの作成より前）と、確保の直前の 2 回です。**1 つでも満たさなければ、理由と実測値を表示し、何も変更せず中止します。減らして続行することはしません。**

| 条件 | 実機（既定、`NFR-DEP-12`） | 検証用 VM（`HP_PROFILE=vm` を指定したときだけ） |
|---|---|---|
| 確保後の hugepages ÷ MemTotal | 20% 以下 | 30% 以下 |
| 確保後の hugepages | 4,096 MiB 以下 | 4,096 MiB 以下 |
| 確保後の MemAvailable | 4,096 MiB 以上 | 2,048 MiB 以上 |

- 判定は [setup/mtl-loopback/hugepages.sh](setup/mtl-loopback/hugepages.sh) の 1 か所にまとめています。「確保後」は、既に確保されている分を含みます
- 空きが足りていて増やす必要が無い場合も、今の状態が条件を満たさなければ中止します
- カーネルが一部しか確保できなかった場合は、元の値に戻して中止します
- `PREFLIGHT_ONLY=1` では、判定の結果を表示するだけです（確保しないため、中止しません）
- 以前の `HP_MAX_PCT`・`MEM_RESERVE_MB` は廃止しました。指定すると中止します

**実機のメモリ量で成り立たない場合は、`HP_PROFILE=vm` やページ数の変更で通さず、結果を報告します。**

判定だけを行うには、次を実行します（読み取りのみ。root は不要）。

```bash
bash setup/mtl-loopback/hugepages.sh 1024        # 実機の条件。数字は必要な空きページ数
bash setup/mtl-loopback/hugepages.sh --vm 1024   # 検証用 VM の条件
bash setup/mtl-loopback/test-hugepages.sh        # 判定そのものの試験（実際の hugepages には触れない）
```

検証用 VM の値の根拠: 付録F-9 では、MemTotal 7,422 MiB に 2,048 MiB（27.6%）を確保した状態でメモリ不足に至りました。上限 30% はこの構成を通すため、下限は「今の MemAvailable」で見ます（F-9 の主因は hugepages の量だけでなく、Hyper-V の動的メモリによる回収も疑われます）。

### 符号化の判断材料（作業D、env.txt）

ステップ1d から、検証スクリプトの `env.txt` に次の 4 行を出します。確認するだけで、導入も設定の変更もしません。全文は同じディレクトリの `dev-dri.txt`、`vainfo.txt`、`ffmpeg-encoders-*.txt` にあります。

| 行 | 内容 |
|---|---|
| `/dev/dri` | 有無と、`ls -l /dev/dri` のデバイス名・権限・グループ |
| `vainfo` | 有無と、ドライバ、H.264 のエンコードのエントリポイントの数（無ければ「無し」） |
| ffmpeg エンコーダ | `/opt/multiviewer-verify/prefix/bin/ffmpeg` とシステムの ffmpeg（あれば）の `-encoders` に `h264_vaapi`・`libx264`・`h264_qsv` があるか |
| `scaling_governor` | `/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor`（無ければ「無し」） |

#### 後片付け（ステップ1d の VM 確認の分）

```bash
sudo rm -rf /opt/multiviewer-verify/logs/receiver-1d-* /opt/multiviewer-verify/logs/shm-feeder-* /opt/multiviewer-verify/receiver-1d
ls /dev/shm | grep '^mv-verify-\|^mv-feeder-test-'   # 何も出なければ共有メモリは残っていない
```

## ステップ1e：1080/59.94p と、受信中の切り替え・拒否

### 目的

受信部を要件定義書 v6.1 に合わせた変更を確かめます。動作の説明は [receiver/README.md](receiver/README.md) の「素材の設定と、拒否したときの動作」を参照してください。

| 確認 | 内容 | 関係する要件 | 実施する場所 |
|---|---|---|---|
| 単体試験 | 受け付けるフォーマット、重複と本数の判定、拒否したときの扱い、「Leave」の表示名 | `IF-VID-01`、`IF-VID-02`、`FR-SRC-16`、`FR-SRC-17`、`FR-CMP-11` | VM（MTL 不要） |
| u1・u2 | 1080/59.94p を 1 系統、2 系統で受信できる | `IF-VID-01`、`IF-VID-05` | VM |
| u3 | 受信中に素材を切り替えられ、他の系統が欠けない。所要時間の記録 | `FR-SRC-18` | VM |
| u4 | 重複・3 本目の 59.94p・対応範囲外の SDP を拒否し、元の受信（または Leave と元の割り当て）を保つ | `FR-SRC-16`、`FR-SRC-17`、`FR-VID-03` | VM |
| — | 59.94p 2 系統＋59.94i 2 系統の同時受信（ST 2022-7 の両系） | `AC-VID-11` | **実機のみ**（4 vCPU に収まらない） |

### 単体試験

MTL も hugepages も root も要りません。

```bash
make -C receiver test       # test_sdp、test_admit、test_ipc。それぞれの最後の行が「0 件 NG」であること
```

生成物は `receiver/build/`（Git の管理外）です。

### VM での確認（試験 U、ループバック）

#### 方式

- 検証スクリプトに試験 **U** を加えました（`SCENARIOS=U`）。安全上の配慮と前提条件はステップ1b と同じで、加えて **CPU 4 個と `python3`** が要ります（無ければ「実施できず」と表示します。足りないものを導入はしません）
- 構成はステップ1d の t1 と同じ形です。受信部のスケジューラは 1 個（lcore 1、帯域枠は MTL の既定）、送信は CPU 2,3
- 切り替えと拒否は、受信部の検証用オプション `--switch-at`・`--enable-at` で、決めた時刻（受信開始からの秒）に行います

| 試験 | 送信 | 受信部 | 操作 |
|---|---|---|---|
| u1 | 59.94p 1 本＋音声 | 系統1＝59.94p | なし |
| u2 | 59.94p 2 本＋音声 | 系統1・2＝59.94p | なし |
| u3 | 59.94i 3 本＋音声 | 系統1・2＝59.94i | 系統1 の素材を 10・15・20 秒に切り替える（送信側の系統 1→3→1→3） |
| u4 | 59.94p 1 本、59.94i 1 本＋音声 | 系統1・2＝59.94p（系統2 は送信なし）、系統3＝59.94i、系統4＝Leave（59.94p を割り当て済み） | 系統3 と系統4 に、重複（10・16 秒）、3 本目の 59.94p（12・17.5 秒）、対応範囲外（14・19 秒）を設定する。最後に系統4 を有効に戻す（20.5 秒。系統1 と重複）。**7 件すべてが拒否される** |

#### 実行する

```bash
cd ~/multi_viewer-dev                                                    # 方法B で転送した場所（GitHub から取得した場合は cd ~/multi_viewer && git pull）
sudo HP_PROFILE=vm PREFLIGHT_ONLY=1 bash setup/mtl-loopback/run-receiver-1b-loopback.sh  # ビルド・単体試験・安全確認だけ
sudo HP_PROFILE=vm SCENARIOS=U bash setup/mtl-loopback/run-receiver-1b-loopback.sh       # 試験 U（4 つの試験で 3〜4 分ほど）
```

| 変数 | 既定値 | 意味 |
|---|---|---|
| `U_CASES` | `u1 u2 u3 u4` | 行う試験。例 `U_CASES="u4"` |
| `U_RUN_S` | 30 | 各試験で送信する秒数（28 以上） |
| `HUGEPAGES_2M`／`HP_PROFILE` | 1024／`real` | 必要な 2MiB ページの空きと、[hugepages の条件](#hugepages-の条件)（検証用 VM では `vm`） |

#### 結果を読む

画面の最後（`report.txt`）に、試験ごとの結果が出ます。根拠は `U-u1/`〜`U-u4/` の `judge.txt` です。

| 試験 | PASS の条件 |
|---|---|
| 共通 | 受信している系統が 59.94/s（±2%）、並びの乱れ 0、音声がステップ1b と同じ基準。**欠けと抜けが 0**（送信の始まりと終わりの 0.5 秒は数えない。ステップ1b〜1d の「1% 以下」より厳しい） |
| u1・u2 | 1 枚が 1,080 ライン、5,184,000 バイト |
| u3 | 系統1 の画素に書かれた系統番号が 1→3→1→3 の順に変わり、それぞれの区間で欠けが 0。系統2 は最初から最後まで欠けが 0 で、セッションを作り直していない |
| u4 | 7 件の拒否が、種類・理由・時刻・素材とともに状態 JSON の `last_rejection` に残る。系統3 は受信を続け（欠け 0、セッションを作り直していない）、系統4 は `disabled`（Leave）のまま、元の割り当て（`sdp.file`）を保つ |

| 結果 | 意味 |
|---|---|
| 判定できず | 送信が 59.94/s を出せず、条件を満たせなかった（送信側の不足） |
| 測定不能 | VM の CPU が尽きて（全体 97% 以上、または steal 2% 以上）、条件を満たせなかった |
| 観測できず | 切り替えや拒否の時刻が、送信の時間に収まらなかった |

u3 の「指示から最初の 1 枚まで」の時間は、目標の 1 秒（`FR-SRC-18`）と比べて表示します。**目標を超えても FAIL にはしません**（VM の値であり、画面に出るまでの時間でもないため）。

終了コードは、0＝単体試験と U がすべて PASS、1＝FAIL・判定できず・測定不能・観測できず・実施できず、3＝準備の失敗・安全確認・`NFR-DEP-12` で中止 です。

#### 報告する

```bash
sudo tar -czf ~/receiver-1e-logs.tar.gz -C /opt/multiviewer-verify/logs "$(sudo ls -t /opt/multiviewer-verify/logs | grep '^receiver-1e-' | head -n1)"
sudo chown "$USER" ~/receiver-1e-logs.tar.gz
```

#### 後片付け（ステップ1e の VM 確認の分）

```bash
sudo rm -rf /opt/multiviewer-verify/logs/receiver-1e-*
ls /dev/shm | grep '^mv-verify-'   # 何も出なければ共有メモリは残っていない
```


---

## ステップ2以降

ステップ2以降の検証手順は、各ステップの完了時に本書へ追記します。受け入れ基準（要件定義書 第9章）の最終判定は、すべて実機で人が行います。
