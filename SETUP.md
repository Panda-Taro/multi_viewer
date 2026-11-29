# MultiViewer 構築・動作確認手順書

## 本書の位置づけ

本書は、MultiViewer を **Ubuntu Server の実機で構築し、動作を確認するための手順書** です。

- 開発（コードとスクリプトの作成）は Windows の開発環境で行い、実行と動作確認は人が実機で行います。開発環境は ST 2110 のストリーム環境から分離しています
- 実装は全 8 ステップに分けて進めます。本書もステップごとに検証手順を追記し、ステップ7で完成させます
- 受け入れ基準（[要件定義書](MultiViewer要件定義書.md) 第9章、112 件）の検証は、すべて実機で人が行います

| ステップ | 本書の該当箇所 |
|---|---|
| 0 | [ステップ0：環境検証](#ステップ0環境検証) |
| 1〜7 | 各ステップの完了時に追記します |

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
| 既存サービスの停止・無効化 | avahi-daemon、systemd-timesyncd 等も含め、状態を読むだけです |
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
| ディスク | `/opt` に 20GiB 以上の空き |
| 復旧手段 | 物理コンソール（HDMI＋キーボード）を確保しておくこと（`CON-HW-07`）。本スクリプトはネットワーク設定に触れませんが、構築作業の基本として確保してください |

プロキシ経由でインターネットに出る環境では、`http_proxy` / `https_proxy` を設定したうえで `sudo -E` で実行してください。

### 手順1：スクリプトを実機に配置する

次のどちらかの方法で配置します。

**方法A：実機で GitHub から取得する（推奨）**

```bash
cd ~
git clone https://github.com/Panda-Taro/multi_viewer.git
cd multi_viewer
```

**方法B：Windows の開発環境から転送する**

PowerShell で次を実行します（`<user>` と `<server>` は実機に合わせて読み替えてください）。

```powershell
scp D:\development\004_MultiViewer\setup\verify-environment.sh <user>@<server>:~/
```

### 手順2：実行する

SSH が切断されても処理が止まらないように、`tmux` の中で実行することを推奨します。

```bash
tmux new -s verify
sudo bash setup/verify-environment.sh        # 方法Bの場合は sudo bash ~/verify-environment.sh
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

何度実行しても問題ありません。ビルドは毎回 `/opt/multiviewer-verify/src` と `/opt/multiviewer-verify/prefix` を作り直します。ログは消さずに蓄積します。

### 手順3：結果を読む

スクリプトは次の 6 フェーズを順に実行します。途中のフェーズが失敗しても、後続のフェーズを可能な範囲で続行し、最後に結果一覧を表示します。

| フェーズ | 内容 |
|---|---|
| A | 環境情報の収集（OS、CPU の P-core/E-core 構成、メモリ、NIC、PTP タイムスタンプ能力、AF_XDP、GPU/VAAPI、hugepages、インターネット到達性） |
| B | 依存パッケージの導入 |
| C | MTL のビルド（xdp-tools/libbpf → DPDK＋MTL パッチ → MTL）、MtlManager（AF_XDP 用の常駐プロセス）が生成されることの確認 |
| D | FFmpeg（MTL 連携プラグイン付き）のビルド、VAAPI での H.264 試験エンコード（B フレームが無いことの確認） |
| E | MediaMTX の取得、WHEP の応答と STUN/TURN 無効化設定の確認 |
| F | linuxptp のビルド、`clientOnly` 設定の確認 |

最後に、次のような結果一覧が出ます。

```
 [PASS] A-01  OS
               理由: Ubuntu 26.04 LTS
               要件: CON-HW-01
 [FAIL] D-04  H.264 Bフレーム無効
               理由: h264_vaapi でのエンコードに失敗（GPUオフロード不可）
               要件: CON-HW-08, FR-CMP-07, IF-RTC-03
 ...
 PASS=28  FAIL=1  WARN=2  SKIP=0
 最終判定: ステップ1に進めません（FAIL が 1 件あります）。
```

| 表示 | 意味 |
|---|---|
| PASS | 要件を満たしている |
| FAIL | 要件を満たしていない。「要件」欄の要件 ID に抵触する |
| WARN | 要件上は許容範囲だが、注意が必要（例：メモリが推奨値未満、PTP がソフトウェアタイムスタンプのみ） |
| SKIP | 前のフェーズが失敗したため実施できなかった |

**最終判定** の行に、ステップ1に進めるかどうかが表示されます。

- **FAIL が 1 件でもあれば、ステップ1には進めません**
- SKIP がある場合も進めません（原因となった FAIL を先に解消します）
- WARN だけの場合は進めますが、内容を報告してください

### 手順4：報告する

結果にかかわらず、次のファイルを開発側に共有してください。

| ファイル | 場所 |
|---|---|
| 全体ログ | `/opt/multiviewer-verify/logs/verify-YYYYMMDD-HHMMSS.log` |
| 結果一覧（TSV） | `/opt/multiviewer-verify/logs/verify-YYYYMMDD-HHMMSS-summary.tsv` |
| 個別のビルドログ | `/opt/multiviewer-verify/logs/build-YYYYMMDD-HHMMSS/*.log` |

**FAIL が出た場合** は、特に次の点を報告してください。

1. 結果一覧の FAIL の行（項目 ID、理由、要件 ID）
2. ビルドの失敗であれば、画面に表示された「エラー箇所の抜粋」と、該当する個別ビルドログ（例：`build-*/dpdk.log`、`build-*/mtl.log`、`build-*/ffmpeg.log`）
3. 何か手を加えて再実行した場合は、その内容

FAIL が出ても、**別の方式（別のライブラリやコンテナ等）で代替してはいけません。** 付録B のソフトウェアスタックは確定事項で、変更が必要な場合は判断内容と根拠を報告し、承認を得てから進めます（`CON-SW-06`）。

ログをまとめて持ち出す場合の例：

```bash
sudo tar -czf ~/verify-logs.tar.gz -C /opt/multiviewer-verify logs
sudo chown "$USER" ~/verify-logs.tar.gz
```

### 後片付け（必要な場合のみ）

検証用の成果物はすべて `/opt/multiviewer-verify/` にあります。不要になったら削除できます。

```bash
sudo rm -rf /opt/multiviewer-verify
```

apt で導入したパッケージは、全体ログの「導入済みパッケージとバージョン」に一覧があります。本番のビルドでも同じものを使うため、通常は残しておいて問題ありません。

---

## ステップ1以降

ステップ1以降の検証手順は、各ステップの完了時に本書へ追記します。受け入れ基準（要件定義書 第9章）の検証は、すべて実機で人が行います。
