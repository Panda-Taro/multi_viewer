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
- `FR-GUI-25`、`AC-GUI-02`、`AC-GUI-09` の試験は、毎回ユーザーの許可を得てから行う
- hugepages を確保する前に、必ず [setup/mtl-loopback/hugepages.sh](setup/mtl-loopback/hugepages.sh) で判定する。PC④では既定の実機の条件（`NFR-DEP-12`：MemTotal の 20% 以下かつ 4,096 MiB 以下、確保後の MemAvailable 4,096 MiB 以上）を使う。`HP_PROFILE=vm`（30%・2,048 MiB）は検証用 VM だけで使う。実機のメモリ量で成り立たない場合は、変更せず報告する
- PC④への導入作業（パッケージの追加、OS の設定変更など）は、既存の [setup/](setup/) と [SETUP.md](SETUP.md) に必ず反映し、まっさらな Ubuntu から復元できる状態を保つ
- パスワードや鍵はコミットしない
- 実機のアドレスや識別子（IP・マルチキャストアドレス、PTP の GM 識別子、Sender 名など）はコミットしない。文書と試験には架空の値を使い、対応表は Git 管理外の `docs/Claude outputs/` に置く
