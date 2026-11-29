# 同梱フォント

メディアストリームチェックの PDF レポートをサーバー側で生成する際に使う日本語フォントです（`FR-CHK-32`）。運用時はインターネットに接続しないため（`NFR-SEC-03`）、リポジトリに同梱しています。本番では `/opt/multiviewer/` 配下に配置します（付録E-5 6b、ステップ7）。

| 項目 | 内容 |
|---|---|
| ファイル | `NotoSansJP-Regular.otf` |
| フォント名 | Noto Sans JP Regular（Version 2.004） |
| 形式 | OpenType（CFF アウトライン） |
| 著作権 | © 2014-2021 Adobe (http://www.adobe.com/) |
| ライセンス | SIL Open Font License 1.1（[OFL.txt](OFL.txt)） |
| 取得元 | https://github.com/notofonts/noto-cjk `Sans/SubsetOTF/JP/NotoSansJP-Regular.otf`（コミット `165c01b46ea533872e002e0785ff17e44f6d97d8`） |
| SHA-256 | `dff723ba59d57d136764a04b9b2d03205544f7cd785a711442d6d2d085ac5073` |

- 改変せず、取得したまま同梱しています。
- OFL は再配布時にライセンスを添付することを条件としています。`OFL.txt` を削除しないでください。
- 再配布が許諾されていないフォント（Windows 同梱の MS ゴシック、メイリオ等）をこのディレクトリに置いてはいけません。
- CFF 形式に対応した PDF ライブラリを選ぶ必要があります（ライブラリはステップ6で `CON-SW-06` の手順に従って確定します）。
