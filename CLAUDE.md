# MultiViewer 開発ルール

仕様は [MultiViewer要件定義書.md](MultiViewer要件定義書.md)、構築と動作確認の手順は [SETUP.md](SETUP.md)、全体像と進捗は [README.md](README.md) を参照する。

## 使用するPC

| PC | 役割 | 環境 |
|---|---|---|
| PC③ | 開発（ソースの編集、Git の操作） | Windows（このPC） |
| PC④ | ビルドと実行 | Ubuntu Server、Minisforum MS-01 |

PC④の接続先：SSH の別名 `ms01`。IP アドレスは PC③ の `~/.ssh/config` に置き、リポジトリには書かない（公開リポジトリのため）。PC④は未接続で、IP アドレスは未定

## 作業の流れ

1. ソースの編集は PC③ だけで行う。PC④上では直接編集しない
2. 変更を PC③ から PC④ へ SSH で転送する（SETUP.md の方法B）。`git clone`／`git pull` は正式な導入・更新の手順であり、開発中は使わない
3. PC④でのビルド・起動・ログ確認まで、Claude が SSH 経由で自分で行う。要件定義書 第9章の受け入れ基準の最終判定はユーザーが行う
4. 動作確認が済んでから、PC③ で main へコミットして push する。PC④が使えない間は例外として確認前に push してよいが、コミットメッセージに「実機未確認」と書く

## 守ること

- 要件定義書のマスターは、このリポジトリの [MultiViewer要件定義書.md](MultiViewer要件定義書.md) の1つだけとする
- **PC④の SSH 用 NIC の設定は、ユーザーの許可なく変更しない**
- 次の操作を伴う試験は、毎回ユーザーの許可を得てから行う。一覧にない試験でも、これらの操作を伴う場合は同じ扱いとする
  - **ネットワーク設定の変更**（IPアドレス、ゲートウェイ、役割の割り当て、`netplan apply`、経路や `rp_filter` の設定、自動で元に戻す動作）：`FR-GUI-25`、`FR-GUI-34`、`FR-GUI-35`、`FR-GUI-37`、`FR-GUI-59`、`AC-GUI-02`、`AC-GUI-09`、`AC-GUI-10`、`AC-GUI-12`、`AC-GUI-25`〜`AC-GUI-27`、`AC-NFR-02`、`AC-NFR-04`、`AC-LOG-08`、付録G-4の「物理NICのポート割り当て」、付録G-8の「別のネットワークからの応答」「再起動なしの反映」「別のネットワークのPTP」
  - **サーバーの再起動・電源断**：`FR-GUI-63`、`FR-CHK-13`、`AC-GUI-10`、`AC-GUI-13`、`AC-GUI-25`、`AC-GUI-32`、`AC-DEP-06`、`AC-DEP-08`、`AC-DEP-09`、`AC-DEP-13`、`AC-NMS-07`、`AC-NMS-11`、`AC-CHK-09`、`AC-CHK-28`、`AC-NFR-04`、`AC-LOG-08`
- 上の試験の許可を求めるときは、SSH が切れる可能性の有無と、物理コンソール（HDMI とキーボード）を使えるかを確認する
- hugepages を確保する前に、必ず [setup/mtl-loopback/hugepages.sh](setup/mtl-loopback/hugepages.sh) で判定する。PC④では既定の実機の条件（`NFR-DEP-12`：MemTotal の 20% 以下かつ 4,096 MiB 以下、確保後の MemAvailable 4,096 MiB 以上）を使う。`HP_PROFILE=vm`（30%・2,048 MiB）は検証用 VM だけで使う。実機のメモリ量で成り立たない場合は、変更せず報告する
- PC④への導入作業（パッケージの追加、OS の設定変更など）は、既存の [setup/](setup/) と [SETUP.md](SETUP.md) に必ず反映し、まっさらな Ubuntu から復元できる状態を保つ
- パスワードや鍵はコミットしない
- 実機のアドレスや識別子（IP・マルチキャストアドレス、PTP の GM 識別子、Sender 名など）はコミットしない。文書と試験には架空の値を使い、対応表は Git 管理外の `docs/Claude outputs/` に置く
