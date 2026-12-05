#!/usr/bin/env bash
# =============================================================================
# MultiViewer 環境検証スクリプト（ステップ0）
#
#   目的: 要件定義書 付録B で確定したソフトウェアスタック
#         （MTL / FFmpeg（ライブラリとして使用、v4.3） / MediaMTX / linuxptp）が、
#         デプロイ先の Ubuntu Server 26.04 LTS 系で実際にビルド・動作できるかを、
#         アプリケーションコードを書く前に確認する（付録A-4 留意点7）。
#         ハードウェア移設時の適合確認にも使う（NFR-MNT-02）。
#
#   判定は次の 2 系統に分けて出す（1 回の実行で両方が出る）。
#     ソフトウェア判定 … このOSでスタックがビルド・動作するか
#                        （OS、カーネル機能、インターネット到達、時刻同期デーモンの検出、
#                          依存導入、各ビルド、自前のプロセスから libmtl・FFmpeg ライブラリを
#                          リンクできるか、ハードウェアに依存しない動作確認）
#     ハードウェア判定 … この機械が要件を満たすか
#                        （CPU、メモリ、ディスク、NIC、PTPタイムスタンプ、GPU/VAAPI、hugepages）
#   検証用 VM ではハードウェア判定は FAIL になるが、ソフトウェア判定はそれと独立に読み取れる。
#
#   ステップ1に進む条件（2段階。ステップ0 追補3）
#     ソフトウェア判定が PASS（検証用 VM で可） → ステップ1の実装に着手してよい
#     対象機でハードウェア判定が PASS           → ステップ1の実機での検証に進んでよい
#   実装は Windows 上で行いハードウェアを必要としないが、実装が正しいかは
#   対象機での検証が済むまで確定しない。
#
#   本スクリプトは本番セットアップ（setup.sh、ステップ7）とは別物である。
#
#   使い方:
#     sudo bash verify-environment.sh               # 全フェーズ（A〜F）を実行
#     sudo bash verify-environment.sh --info-only   # フェーズAのみ（何も導入しない）
#
#   ---------------------------------------------------------------------------
#   このスクリプトが「行わないこと」（NFR-DEP-06、付録E-5、ステップ0指示）
#   ---------------------------------------------------------------------------
#     - NIC の IP アドレス等、ネットワーク設定を一切変更しない（netplan に触れない）
#     - サーバーを再起動しない
#     - 既存のシステムサービスを停止・無効化しない
#       （avahi-daemon、systemd-timesyncd、chrony 等も含め、systemctl の変更系操作は行わない。
#         時刻同期デーモンは検出して報告するだけで、停止はステップ7の本番セットアップで行う）
#     - 既存パッケージを削除・ダウングレードしない（apt-get --no-remove で保証）
#     - /etc/sysctl.conf 等の永続設定を書き換えない（hugepages は読み取りのみ）
#     - XDP プログラムを NIC に装着しない（ドライバによってはリンクが瞬断するため）
#     - PTP パケットを送出しない（ptp4l は存在しないインターフェース名で設定解釈のみ確認）
#     - /usr/local や /etc にビルド成果物を置かない。成果物はすべて
#       /opt/multiviewer-verify/ 配下に置き、本番ディレクトリ /opt/multiviewer/ は作らない
#       （NFR-DEP-08）
#     - 行う変更は「apt による依存パッケージの追加」と
#       「/opt/multiviewer-verify/ 配下への書き込み」だけである
#
#   再実行可能（2回実行してもエラーで止まらない）。ビルド系フェーズは毎回
#   /opt/multiviewer-verify/{src,prefix} を作り直す。ログは消さずに蓄積する。
#   ディスク容量を節約するため、各ビルドが成功したら、以降で使わないソースと
#   中間生成物をその場で削除する（導入物は prefix に残る。ログは削除しない）。
#
#   アンインストール: sudo rm -rf /opt/multiviewer-verify
#   （apt で導入したパッケージはログの「導入したパッケージ」一覧を参照）
# =============================================================================

set -u
set -o pipefail
# set -e は使わない。途中のフェーズが失敗しても、後続フェーズを可能な範囲で続行する。

# -----------------------------------------------------------------------------
# 固定バージョン（NFR-DEP-09、CON-SW-03、CON-SW-07）
#   タグに加えてコミットハッシュも固定し、取得後に一致を検証する。
#   上流でタグが付け替えられた場合は不一致として FAIL にする。
#   バージョン確認日: 2026-11-30
# -----------------------------------------------------------------------------

# Media Transport Library（MTL）
#   v26.09: 2026-09-30 リリース（GitHub Release、prerelease ではない）。確認時点の最新安定版。
#   選定理由: 最新安定版であり、DPDK 26.07 に対応する。
#   付録B（v4.3）により、自前の受信プロセスから st20p / st30p を直接使う
#   （interlaced=true でフィールド単位に受信。ST2022-7 は num_port=2 で指定）。
#   当初は FFmpeg プラグインの冗長オプション（r_port / r_rx_ip）も選定理由に挙げていたが、
#   プラグインは本線で使わなくなったため理由から外した。
MTL_REPO="https://github.com/OpenVisualCloud/Media-Transport-Library.git"
MTL_TAG="v26.09"
MTL_COMMIT="9762c314ed24bd628d3f808b95a94c3aa8525723"

# DPDK（MTL は AF_XDP バックエンド使用時も DPDK の API を用いるため必須。MTL doc/build.md）
#   v26.07: MTL v26.09 の versions.env（DPDK_VER=26.07）が指定する版。
#   MTL 同梱の patches/dpdk/26.07/*.patch を git am で適用する（上流手順どおり）。
DPDK_REPO="https://github.com/DPDK/dpdk.git"
DPDK_TAG="v26.07"
DPDK_COMMIT="93ecf13ac97335e8afe81b57a36cc43f87669259"

# xdp-tools（libxdp）/ libbpf（AF_XDP バックエンドに必須）
#   MTL v26.09 の versions.env（XDP_TOOLS_VER=1.6.3、EBPF_VER=1.5.0）が指定する版。
#   上流スクリプト（script/build_ebpf_xdp.sh）は /usr/local と /etc/ld.so.conf.d に
#   書き込むため使用せず、同じ版・同じ手順を本スクリプト専用の prefix に対して再現する。
XDPTOOLS_REPO="https://github.com/xdp-project/xdp-tools.git"
XDPTOOLS_TAG="v1.6.3"
XDPTOOLS_COMMIT="8fbad9f0af621a22aa87ff2520b3735915b1f0fd"
LIBBPF_REPO="https://github.com/libbpf/libbpf.git"
LIBBPF_TAG="v1.5.0"
LIBBPF_COMMIT="09b9e83102eb8ab9e540d36b4559c55f3bcdb95d"

# FFmpeg
#   付録B（v4.3）: FFmpeg はライブラリ（libavcodec / libavutil / libavformat）として
#   自前の合成プロセスから使う。MTL 連携プラグインは本線で使わないため、
#   プラグインなしでビルドする（ステップ0 追補3。旧 D-02「プラグインの確認」は廃止）。
#   n7.0.3: 2025-08-05。7.0 系の最新の正式リリースタグ。
#   当初の選定理由は、MTL v26.09 のプラグインが FFmpeg 7.0 系を対象とすること
#   （versions.env の FFMPEG_VERSION=7.0）だった。プラグインを使わなくなった後も
#   固定版は変えない（版の変更は CON-SW-06 の境界に当たる）。
#   上流の build.sh は release/7.0 ブランチの先端を取得するが、ブランチ先端は固定できない
#   ため（NFR-DEP-09）正式タグを採る。
FFMPEG_REPO="https://github.com/FFmpeg/FFmpeg.git"
FFMPEG_TAG="n7.0.3"
FFMPEG_COMMIT="eaddd1d7140bab19e5a4403d3c0f61fe5f59cb75"
#   n7.0.3 の各ライブラリの版（libavcodec/version.h・version_major.h 等）。D-06 で、
#   pkg-config が参照する FFmpeg が本スクリプトでビルドしたものであることの確認に使う。
FFMPEG_LIBAVCODEC_VER="61.3.100"
FFMPEG_LIBAVFORMAT_VER="61.1.100"
FFMPEG_LIBAVUTIL_VER="59.8.100"

# MediaMTX（配信層。WHEP）
#   v1.21.4: 2026-11-15 リリース。確認時点の最新安定版。
#   公式リリースのバイナリを取得し、公式 checksums.sha256 の値で検証する。
MEDIAMTX_VER="v1.21.4"
MEDIAMTX_URL="https://github.com/bluenviron/mediamtx/releases/download/${MEDIAMTX_VER}/mediamtx_${MEDIAMTX_VER}_linux_amd64.tar.gz"
MEDIAMTX_SHA256="be0c05d9c8af8338116977e7f1c3fcb409fbf882075e5ab075cf8baad76a59d2"

# linuxptp（時刻同期層。ptp4l / phc2sys / pmc）
#   v4.4: 2024-09-07。確認時点の最新タグ。clientOnly 設定（FR-PTP-05、付録A-3）を持つ。
LINUXPTP_REPO="https://github.com/richardcochran/linuxptp.git"
LINUXPTP_TAG="v4.4"
LINUXPTP_COMMIT="0188667308e62b6ac61151193320ec052e2fd023"

# -----------------------------------------------------------------------------
# ビルド上の回避策（CON-SW-07 による記録。2026-12-01、ステップ0 追補2）
#   Ubuntu 26.04（GCC 15.2.0 / glibc 2.43）で、固定版のソースが -Werror により失敗する
#   ことへの対処。いずれもビルドフラグの調整だけであり、ソースへのパッチ、版の変更、
#   コンパイラの変更は行っていない（CON-SW-06）。
#
#   (1) libbpf v1.5.0（C-02）
#     症状 : libbpf.c:8183「assignment discards 'const' qualifier from pointer target type」
#            が -Werror により致命エラーになる。
#     原因 : glibc 2.43 で、strchr / strstr 等が「引数が const ならば const を返す」マクロに
#            なった（glibc 2.43 の NEWS、string/string.h）。このマクロは __GLIBC_USE (ISOC23)
#            のときに有効になり、_GNU_SOURCE を定義すると -std の指定にかかわらず有効になる
#            （include/features.h）。libbpf.c は先頭で _GNU_SOURCE を定義している。
#            したがって、言語標準の指定（-std=gnu17 等）だけでは解消しない。
#     対処 : -Wno-error=discarded-qualifiers（警告はログに残し、致命エラーにはしない）。
#            該当箇所（kallsyms_cb）は strstr の戻り値をポインタ差の計算に使うだけで、
#            書き込みには使っていない。
#            あわせて -std=gnu89 を指定する。これは libbpf 自身の src/Makefile 37行
#            （CFLAGS ?= -g -O2 -Werror -Wall -std=gnu89）が指定する言語標準である。
#            xdp-tools の lib/Makefile は libbpf の CFLAGS を自分の値で上書きして渡すため
#            -std=gnu89 が落ち、GCC 15 の既定（gnu23）でコンパイルされていた。それを戻す。
#     渡し方: libbpf の src/Makefile は ALL_CFLAGS の末尾に $(EXTRA_CFLAGS) を連結する。
#            xdp-tools 自身の Makefile / configure は EXTRA_CFLAGS を参照しないため、
#            環境変数 EXTRA_CFLAGS で渡すと libbpf だけに効く。
#   (2) MTL v26.09（C-04）
#     症状 : lib/src/st2110/pipeline/st40_pipeline_rx.c の snprintf が -Wformat-truncation
#            （_FORTIFY_SOURCE による __builtin___snprintf_chk）で警告され、-Werror により
#            致命エラーになる。
#     原因 : MTL は meson の werror オプションを使っていない。buildtype が debug 以外のとき、
#            -Werror を各ターゲットの c_args / cpp_args に直接追加している（lib/meson.build 91行、
#            app/meson.build 61行、manager/meson.build 26行、plugins/meson.build 27行 ほか）。
#            このため -Dwerror=false は効かない。buildtype=debug にすると -Werror は外れるが、
#            最適化が無効になり試験用コード（MTL_SIMULATE_PACKET_DROPS）が組み込まれるため採らない。
#     対処 : -Wno-error=format-truncation を環境変数 CFLAGS / CXXFLAGS で渡す。build.sh の
#            meson setup は c_args を指定しないため、meson が環境変数を取り込む。
#            GCC の -Wno-error=<警告名> は、後に -Werror があっても当該警告だけを致命エラーにしない。
#            該当箇所は直前で num_port を MTL_SESSION_PORT_MAX に制限しており、誤検知と判断した。
# -----------------------------------------------------------------------------
LIBBPF_EXTRA_CFLAGS="-std=gnu89 -Wno-error=discarded-qualifiers"
MTL_EXTRA_CFLAGS="-Wno-error=format-truncation"

# -----------------------------------------------------------------------------
# 必要ディスク容量の見積もり（MiB）。A-05 の表示と、各ビルド前の容量確認に使う。
#   *_PEAK は、検証用 VM での実測（ステップ0 追補4 時点。各ビルドの直後・中間生成物の削除前に
#   増えていた量: DPDK 約 1.8GiB、FFmpeg 約 0.5GiB、その他は各 0.1GiB 以下）に余裕を加えた値。
#   *_KEEP と EST_APT_MB は個別には実測していない見積もり（終了時に表示される
#   「/opt/multiviewer-verify の現在の使用量」が KEEP の合計の実測に当たる）。
#   実行時に各ビルドで実際に増えた量をログに残すので、引き続きその実測値で見直す。
#   *_PEAK: そのビルドの作業中に /opt 側で増える量（ソース＋中間生成物＋導入物）
#   *_KEEP: そのビルドの後、中間生成物を削除して残る量（導入物）
#   FLOOR_*: 空きがこれを下回る場合はビルドを始めない（途中で容量が尽きて
#            ファイルシステムを満杯にしないため）。大きなビルドでは見積もりの半分以下にしてあり、
#            空きが FLOOR 以上・見積もり未満の場合は注意を表示して実施する。小さなビルドでは
#            見積もりより大きいことがあるが、ログ等の書き込みの余地として最低限この空きを求める。
# -----------------------------------------------------------------------------
EST_APT_MB=1500          # フェーズB の依存パッケージ（/usr 側。/opt と同じファイルシステムなら合算する）
EST_XDP_PEAK_MB=150;     EST_XDP_KEEP_MB=20
EST_DPDK_PEAK_MB=2400;   EST_DPDK_KEEP_MB=600
EST_MTL_PEAK_MB=200;     EST_MTL_KEEP_MB=100     # 成功時は C-07 の後に MTL のソースごと削除する
EST_FFMPEG_PEAK_MB=700;  EST_FFMPEG_KEEP_MB=150
EST_MTX_PEAK_MB=150;     EST_MTX_KEEP_MB=120
EST_PTP_PEAK_MB=50;      EST_PTP_KEEP_MB=10
DISK_MARGIN_PCT=150      # 推奨する空き = 必要量 × 1.5（実測に基づく見積もりのため。未実測の頃は 2 倍）
FLOOR_BIG_MB=1024        # DPDK
FLOOR_MID_MB=512         # FFmpeg
FLOOR_SMALL_MB=256       # その他（xdp-tools / libbpf、MTL、MediaMTX、linuxptp）

# -----------------------------------------------------------------------------
# パス
# -----------------------------------------------------------------------------
VERIFY_ROOT="/opt/multiviewer-verify"
SRC_DIR="${VERIFY_ROOT}/src"
PREFIX="${VERIFY_ROOT}/prefix"
LOG_DIR="${VERIFY_ROOT}/logs"
TS="$(date +%Y%m%d-%H%M%S)"
LOG_FILE="${LOG_DIR}/verify-${TS}.log"
SUMMARY_FILE="${LOG_DIR}/verify-${TS}-summary.tsv"
BUILD_LOG_DIR="${LOG_DIR}/build-${TS}"
WORK_TMP="${VERIFY_ROOT}/tmp"

INFO_ONLY=0

# -----------------------------------------------------------------------------
# 結果の記録
# -----------------------------------------------------------------------------
RES_STATUS=()
RES_CAT=()
RES_ID=()
RES_ITEM=()
RES_REASON=()
RES_REQ=()

# 判定の系統（SW=ソフトウェア判定 / HW=ハードウェア判定）
#   ハードウェア判定: A-03〜A-13（CPU、メモリ、ディスク、NIC、PTPタイムスタンプ、GPU/VAAPI、
#                     hugepages）、A-01b（CPUアーキテクチャ）、D-03b（VAAPIデバイスが使えるか）、
#                     D-04（h264_vaapi の実エンコード）
#   ソフトウェア判定: 上記以外のすべて（A-01、A-02、A-14、A-15、フェーズB〜F）
category_of() {
    case "$1" in
        A-01b|A-03|A-04|A-05|A-06|A-07|A-08|A-09|A-10|A-11|A-12|A-13|D-03b|D-04) echo HW ;;
        *) echo SW ;;
    esac
}
cat_label() { if [ "$1" = HW ]; then echo "ハードウェア"; else echo "ソフトウェア"; fi; }

# record <PASS|FAIL|WARN|SKIP> <項目ID> <項目名> <判断理由(1行)> <関連要件ID>
record() {
    local cat
    cat=$(category_of "$2")
    RES_STATUS+=("$1"); RES_CAT+=("$cat"); RES_ID+=("$2"); RES_ITEM+=("$3"); RES_REASON+=("$4"); RES_REQ+=("$5")
    printf '  => [%s] %s %s: %s（%s）〔%s判定〕\n' "$1" "$2" "$3" "$4" "$5" "$(cat_label "$cat")"
}

log()  { printf '%s\n' "$*"; }
sub()  { printf '\n--- %s ---\n' "$*"; }
kv()   { printf '  %-28s %s\n' "$1" "$2"; }

phase_header() {
    # $1: フェーズ名  $2..: 何を確認しているか（人間向けの説明）
    local name=$1; shift
    printf '\n'
    printf '=============================================================================\n'
    printf ' %s\n' "$name"
    printf '=============================================================================\n'
    local line
    for line in "$@"; do printf ' %s\n' "$line"; done
    printf ' 開始: %s\n' "$(date '+%Y-%m-%d %H:%M:%S')"
    printf -- '-----------------------------------------------------------------------------\n'
}

has_cmd() { command -v "$1" >/dev/null 2>&1; }

# 失敗したビルドログから該当箇所を抜き出して表示する
show_excerpt() {
    local lf=$1
    log "  ---- エラー箇所の抜粋（${lf}）----"
    {
        # コンパイラの診断行（「ファイル:行:桁: error:」。-Werror による致命化もここに出る）
        grep -n -E '[^[:space:]]+:[0-9]+(:[0-9]+)?: (fatal )?error:' "$lf" 2>/dev/null
        # その他の失敗行（コンパイルコマンド行の -Werror 等は除く）
        grep -n -i -E '(^|[^a-z])(error|fatal|failed|undefined reference|not found|no such file|no space left)' "$lf" 2>/dev/null \
            | grep -v -i -E 'warning|-Werror|error\.h|errors?=0|_error\.'
    } | sort -t: -k1,1n -u | tail -n 25 | sed 's/^/    /'
    log "  ---- 末尾20行 ----"
    tail -n 20 "$lf" 2>/dev/null | sed 's/^/    /'
    log "  ---- 抜粋ここまで（全文は上記ファイル）----"
}

# run_step <ログ名> <コマンド/関数...>
#   出力は個別ログ（BUILD_LOG_DIR/<ログ名>.log）に保存し、失敗時のみ抜粋を表示する。
run_step() {
    local name=$1; shift
    local lf="${BUILD_LOG_DIR}/${name}.log"
    local t0 rc
    t0=$(date +%s)
    log "  実行中: ${name}（ログ: ${lf}）"
    ( "$@" ) >>"$lf" 2>&1
    rc=$?
    log "  終了: ${name} rc=${rc} 所要 $(( $(date +%s) - t0 )) 秒"
    [ "$rc" -ne 0 ] && show_excerpt "$lf"
    return "$rc"
}

# clone_pinned <URL> <TAG> <COMMIT> <DEST>
#   タグを浅く取得し、コミットハッシュが固定値と一致することを確認する（NFR-DEP-09）。
clone_pinned() {
    local url=$1 tag=$2 commit=$3 dest=$4 actual
    rm -rf "$dest"
    git -c advice.detachedHead=false clone --depth 1 --branch "$tag" "$url" "$dest" || return 1
    actual=$(git -C "$dest" rev-parse HEAD) || return 1
    if [ "$actual" != "$commit" ]; then
        echo "ERROR: ${url} ${tag} のコミットが固定値と一致しない: 期待=${commit} 実際=${actual}"
        return 1
    fi
    echo "OK: ${url} ${tag} = ${actual}"
}

# 安全確認付きの削除（/opt/multiviewer-verify/ 配下以外は絶対に消さない）
safe_rm_verify_dir() {
    local d=$1
    case "$d" in
        "${VERIFY_ROOT}"/?*) rm -rf -- "$d" ;;
        *) log "  内部エラー: 想定外のパスの削除を拒否しました: ${d}"; return 1 ;;
    esac
}

setup_build_env() {
    # 専用 prefix 配下のライブラリを優先して参照させる（/usr/local・/etc は汚さない）
    local arch
    arch=$(gcc -dumpmachine 2>/dev/null || echo x86_64-linux-gnu)
    export PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig:${PREFIX}/lib/${arch}/pkgconfig:${PREFIX}/lib64/pkgconfig:${PREFIX}/share/pkgconfig"
    export LD_LIBRARY_PATH="${PREFIX}/lib:${PREFIX}/lib/${arch}:${PREFIX}/lib64"
    export PATH="${PREFIX}/bin:${PREFIX}/sbin:${PATH}"
    export LIBRARY_PATH="${PREFIX}/lib:${PREFIX}/lib/${arch}:${PREFIX}/lib64"
    export CPATH="${PREFIX}/include"
    RPATH_FLAGS="-Wl,-rpath,${PREFIX}/lib -Wl,-rpath,${PREFIX}/lib/${arch} -Wl,-rpath,${PREFIX}/lib64"
}

# ビルドログから、-Werror で致命エラーになった警告の種類を抜き出す（重複なし・空白区切り）
werror_categories() {
    grep -h -o -E '\[-Werror=[A-Za-z0-9_=-]+\]' "$@" 2>/dev/null \
        | sed -E 's/^\[-Werror=//; s/\]$//; s/=$//' | sort -u | tr '\n' ' ' | sed 's/ $//'
}

# -----------------------------------------------------------------------------
# ディスク容量（見積もりとの比較、実測、中間生成物の削除）
# -----------------------------------------------------------------------------
# 指定パスのファイルシステムの空き（MiB）
avail_mb() { df -Pm "${1:-$VERIFY_ROOT}" 2>/dev/null | awk 'NR==2{print $4+0}'; }
# MiB → GiB（小数1桁）
fmt_gib() { awk -v m="${1:-0}" 'BEGIN{printf "%.1f", m/1024}'; }

DISK_ROWS=()    # "表示名|見積もりMiB|実測MiB（作業中の増加）|終了時の空きMiB"
DISK_SHORT=()   # 容量不足で実施しなかった／容量不足で失敗した可能性のあるビルドの説明
DISK_NOTE=""    # 直前の run_build の容量に関する補足（判定理由に付記する）

# run_build <表示名> <見積もりMiB> <下限MiB> <ログ名> <コマンド/関数...>
#   ビルド前に空き容量を確認し、run_step で実行し、実際に増えた量を記録する。
#   戻り値: 0=成功 / 1=失敗 / 2=容量不足のため実施しなかった
run_build() {
    local label=$1 est=$2 floor=$3 name=$4; shift 4
    local av0 av1 rc
    DISK_NOTE=""
    av0=$(avail_mb); av0=${av0:-0}
    log "  ディスク空き（開始時）: $(fmt_gib "$av0") GiB ／ このビルドの必要見込み: $(fmt_gib "$est") GiB"
    if [ "${av0:-0}" -lt "$floor" ]; then
        DISK_NOTE="ディスク容量不足のため実施せず（空き $(fmt_gib "$av0") GiB、必要見込み $(fmt_gib "$est") GiB）"
        DISK_SHORT+=("${label}: ${DISK_NOTE}")
        DISK_ROWS+=("${label}|${est}|-|${av0}")
        log "  ${DISK_NOTE}"
        return 2
    fi
    if [ "$av0" -lt "$est" ]; then
        log "  注意: 空きが見積もりを下回っています。途中で容量が不足する可能性があります。"
    fi
    run_step "$name" "$@"
    rc=$?
    av1=$(avail_mb); av1=${av1:-0}
    DISK_ROWS+=("${label}|${est}|$((av0 - av1))|${av1}")
    log "  ディスク使用量（このビルドでの増加、実測）: $(fmt_gib $((av0 - av1))) GiB ／ 残り $(fmt_gib "$av1") GiB"
    if [ "$rc" -ne 0 ] && { grep -q -i 'No space left on device' "${BUILD_LOG_DIR}/${name}.log" 2>/dev/null || [ "${av1:-0}" -lt 512 ]; }; then
        DISK_NOTE="ディスク容量不足による失敗の可能性（開始時の空き $(fmt_gib "$av0") GiB、必要見込み $(fmt_gib "$est") GiB、終了時の空き $(fmt_gib "$av1") GiB）"
        DISK_SHORT+=("${label}: ${DISK_NOTE}")
        log "  ${DISK_NOTE}"
    fi
    return "$rc"
}

# reclaim <説明> <パス...>
#   以降のフェーズで使わないソース・中間生成物を削除して容量を空ける。
#   削除できるのは /opt/multiviewer-verify/ 配下だけ（safe_rm_verify_dir）。ログは削除しない。
reclaim() {
    local what=$1 av0 av1 p; shift
    av0=$(avail_mb)
    for p in "$@"; do
        if [ -e "$p" ]; then safe_rm_verify_dir "$p"; fi
    done
    av1=$(avail_mb)
    log "  中間生成物を削除: ${what}（$(fmt_gib $((av1 - av0))) GiB 解放、空き $(fmt_gib "$av1") GiB）"
}

GIT_ID=(-c user.name=multiviewer-verify -c user.email=multiviewer-verify@localhost)
NPROC=$(nproc 2>/dev/null || echo 4)

# =============================================================================
# 事前確認
# =============================================================================
for arg in "$@"; do
    case "$arg" in
        --info-only) INFO_ONLY=1 ;;
        -h|--help)
            # 冒頭の説明コメント（2本目の区切り線まで）を表示する
            awk 'NR>1 && /^# =====/{c++} NR>1{print} c==2{exit}' "$0"; exit 0 ;;
        *) echo "不明な引数: $arg（--info-only / --help のみ指定可能）"; exit 2 ;;
    esac
done

if [ "$(id -u)" -ne 0 ]; then
    echo "このスクリプトは root 権限が必要です（apt による依存パッケージ導入、/opt への書き込みのため）。"
    echo "  sudo bash $0"
    exit 1
fi

mkdir -p "$LOG_DIR" "$BUILD_LOG_DIR" "$WORK_TMP"
# 以降の全出力を標準出力とログファイルの両方に出す
exec > >(tee -a "$LOG_FILE") 2>&1
TEE_PID=$!

START_EPOCH=$(date +%s)
log "MultiViewer 環境検証スクリプト（ステップ0）"
kv "実行日時" "$(date '+%Y-%m-%d %H:%M:%S %Z')"
kv "ホスト名" "$(hostname)"
kv "ログファイル" "$LOG_FILE"
kv "結果一覧（TSV）" "$SUMMARY_FILE"
kv "ビルドログ" "$BUILD_LOG_DIR/"
kv "モード" "$([ "$INFO_ONLY" -eq 1 ] && echo '情報収集のみ（--info-only）' || echo '全フェーズ（A〜F）')"
kv "スクリプト" "$(readlink -f "$0" 2>/dev/null || echo "$0")"

# =============================================================================
# フェーズA：環境情報の収集（読み取りのみ・変更なし）
# =============================================================================
NEED_RECHECK_NIC=0
NEED_RECHECK_GPU=0

phase_a_os() {
    sub "A-01 OS と カーネル"
    local id="" ver="" pretty=""
    if [ -r /etc/os-release ]; then
        # shellcheck disable=SC1091
        . /etc/os-release
        id=${ID:-}; ver=${VERSION_ID:-}; pretty=${PRETTY_NAME:-}
    fi
    kv "ディストリビューション" "${pretty:-不明}"
    kv "カーネル" "$(uname -r)"
    kv "アーキテクチャ" "$(uname -m)"
    if [ "$id" = "ubuntu" ] && [[ "$ver" == 26.04* ]]; then
        record PASS A-01 "OS" "${pretty}" "CON-HW-01"
    else
        record FAIL A-01 "OS" "Ubuntu 26.04 LTS 系ではない（${pretty:-不明}）。本検証は 26.04 系での可否確認が目的" "CON-HW-01"
    fi
    if [ "$(uname -m)" != "x86_64" ]; then
        record FAIL A-01b "CPUアーキテクチャ" "x86_64 ではない（$(uname -m)）。MediaMTX 取得物・ビルド手順は amd64 前提" "CON-HW-08"
    fi

    sub "A-02 カーネルの eBPF / AF_XDP 機能"
    local cfg="/boot/config-$(uname -r)" missing=() item
    if [ -r "$cfg" ]; then
        for item in CONFIG_BPF_SYSCALL CONFIG_XDP_SOCKETS CONFIG_BPF_JIT; do
            if grep -q "^${item}=y" "$cfg"; then kv "$item" "y"; else kv "$item" "未有効"; missing+=("$item"); fi
        done
        if [ ${#missing[@]} -eq 0 ]; then
            record PASS A-02 "カーネルAF_XDP機能" "CONFIG_BPF_SYSCALL / CONFIG_XDP_SOCKETS / CONFIG_BPF_JIT が有効" "CON-HW-04, CON-DEV-02"
        else
            record FAIL A-02 "カーネルAF_XDP機能" "未有効: ${missing[*]}" "CON-HW-04, CON-DEV-02"
        fi
    else
        record WARN A-02 "カーネルAF_XDP機能" "${cfg} が読めず確認できない" "CON-HW-04, CON-DEV-02"
    fi
}

phase_a_cpu() {
    sub "A-03 CPU"
    local model phys logical
    model=$(lscpu 2>/dev/null | sed -n 's/^Model name:[[:space:]]*//p' | head -n1)
    phys=$(lscpu -p=CORE,SOCKET 2>/dev/null | grep -v '^#' | sort -u | wc -l)
    logical=$(nproc --all 2>/dev/null)
    kv "モデル" "${model:-不明}"
    kv "物理コア数" "${phys:-不明}"
    kv "論理コア数" "${logical:-不明}"
    if [ -r /sys/devices/cpu_core/cpus ] && [ -r /sys/devices/cpu_atom/cpus ]; then
        local pc ec
        pc=$(cat /sys/devices/cpu_core/cpus); ec=$(cat /sys/devices/cpu_atom/cpus)
        kv "P-core（論理CPU番号）" "$pc"
        kv "E-core（論理CPU番号）" "$ec"
        record PASS A-03 "CPU構成" "ハイブリッド構成 P-core=${pc} / E-core=${ec}（受信スレッドはP-coreに固定する）" "付録A-4 留意点3"
    else
        kv "P-core / E-core" "ハイブリッド構成ではない（全コア同種）"
        record PASS A-03 "CPU構成" "${model:-不明}、物理${phys}コア/論理${logical}スレッド、非ハイブリッド" "付録A-4 留意点3"
    fi
    if grep -q -w avx2 /proc/cpuinfo 2>/dev/null; then kv "AVX2" "あり"; else kv "AVX2" "なし"; fi
}

phase_a_mem() {
    sub "A-04 メモリ"
    local kb gib
    kb=$(awk '/^MemTotal:/{print $2}' /proc/meminfo)
    gib=$(awk -v k="$kb" 'BEGIN{printf "%.1f", k/1024/1024}')
    kv "搭載量（MemTotal）" "${gib} GiB"
    # 32GB 搭載機の MemTotal はファームウェア予約分を引いて約 31 GiB になる
    if [ "$kb" -ge $((30 * 1024 * 1024)) ]; then
        record PASS A-04 "メモリ" "${gib} GiB（32GB以上相当）" "付録A-4 留意点1"
    else
        record WARN A-04 "メモリ" "${gib} GiB。32GB以上を推奨（hugepage確保に余裕がない）" "付録A-4 留意点1"
    fi
}

phase_a_disk() {
    sub "A-05 ディスク空き容量（/opt）と、本スクリプトの必要容量の見積もり"
    local avail old=0 eff same_fs=0 apt_mb=0 inst run=0 peak=0 need rec spec label p k
    avail=$(avail_mb /opt)
    kv "/opt の空き" "$(fmt_gib "$avail") GiB"
    # 前回の検証成果物（src・prefix）はビルド前に削除するため、空きに含めて考える
    if [ -d "$SRC_DIR" ] || [ -d "$PREFIX" ]; then
        old=$(du -sm "$SRC_DIR" "$PREFIX" 2>/dev/null | awk '{s+=$1} END{print s+0}')
        kv "前回の検証成果物" "$(fmt_gib "$old") GiB（ビルド前に削除するため空きに含める）"
    fi
    eff=$((avail + old))
    # /usr と /opt が同じファイルシステムなら、apt で導入する分も同じ空きから減る
    if [ "$(stat -c %d /opt 2>/dev/null)" = "$(stat -c %d /usr 2>/dev/null)" ]; then same_fs=1; fi
    # 大きな依存（clang / llvm / gcc-multilib）が導入済みなら、apt による増加はほぼ無い
    inst=$(dpkg-query -W -f='${Status}\n' clang llvm gcc-multilib 2>/dev/null | grep -c 'install ok installed')
    if [ "$same_fs" -eq 1 ] && [ "${inst:-0}" -lt 3 ]; then apt_mb=$EST_APT_MB; fi

    log "  本スクリプトの必要容量（見積もり。ピークは検証用 VM での実測に余裕を加えた値。各ビルドの後に中間生成物を削除する前提）"
    log "    B  依存パッケージ（/usr 側）: 約 $(fmt_gib "$EST_APT_MB") GiB（/opt と同じファイルシステム: $([ "$same_fs" -eq 1 ] && echo はい || echo いいえ)、$([ "${inst:-0}" -ge 3 ] && echo '主要パッケージは導入済み' || echo '未導入')）"
    for spec in "C  xdp-tools / libbpf:${EST_XDP_PEAK_MB}:${EST_XDP_KEEP_MB}" \
                "C  DPDK＋MTLパッチ:${EST_DPDK_PEAK_MB}:${EST_DPDK_KEEP_MB}" \
                "C  MTL:${EST_MTL_PEAK_MB}:${EST_MTL_KEEP_MB}" \
                "D  FFmpeg:${EST_FFMPEG_PEAK_MB}:${EST_FFMPEG_KEEP_MB}" \
                "E  MediaMTX:${EST_MTX_PEAK_MB}:${EST_MTX_KEEP_MB}" \
                "F  linuxptp:${EST_PTP_PEAK_MB}:${EST_PTP_KEEP_MB}"; do
        label=${spec%%:*}; p=${spec#*:}; k=${p#*:}; p=${p%%:*}
        [ $((run + p)) -gt "$peak" ] && peak=$((run + p))
        run=$((run + k))
        log "    ${label}: 作業中 約 $(fmt_gib "$p") GiB → 完了後に残る量 約 $(fmt_gib "$k") GiB"
    done
    need=$((peak + apt_mb))
    rec=$((need * DISK_MARGIN_PCT / 100))
    kv "必要量（ピーク時）" "約 $(fmt_gib "$need") GiB（/opt 側のピーク $(fmt_gib "$peak") GiB ＋ apt $(fmt_gib "$apt_mb") GiB）"
    kv "推奨する空き" "$(fmt_gib "$rec") GiB 以上（必要量に $((DISK_MARGIN_PCT - 100))% の余裕を見る）"
    kv "完了後に残る量" "約 $(fmt_gib "$run") GiB（/opt/multiviewer-verify。不要になれば削除できる）"
    kv "実質の空き" "$(fmt_gib "$eff") GiB"
    if [ "$eff" -ge "$rec" ]; then
        record PASS A-05 "ディスク空き" "実質 $(fmt_gib "$eff") GiB（必要見込み $(fmt_gib "$need") GiB、推奨 $(fmt_gib "$rec") GiB 以上）" "NFR-DEP-08"
    elif [ "$eff" -ge "$need" ]; then
        record WARN A-05 "ディスク空き" "実質 $(fmt_gib "$eff") GiB。必要見込み $(fmt_gib "$need") GiB は満たすが、推奨 $(fmt_gib "$rec") GiB 未満で余裕が少ない" "NFR-DEP-08"
    else
        record FAIL A-05 "ディスク空き" "実質 $(fmt_gib "$eff") GiB。必要見込み $(fmt_gib "$need") GiB に約 $(fmt_gib $((need - eff))) GiB 不足（推奨 $(fmt_gib "$rec") GiB 以上）" "NFR-DEP-08"
    fi
}

# AF_XDP の対応区分（ドライバ名から判断する。実際の XDP 装着は行わない）
#   zc     : ネイティブ XDP ＋ AF_XDP ゼロコピー対応（上流カーネルで実績のあるもの）
#   native : ネイティブ XDP 対応だがゼロコピー非対応／限定的
#   ""     : 不明（汎用 SKB モードのみの可能性。低速）
xdp_class() {
    case "$1" in
        i40e|ice|ixgbe|igc|mlx5_core|stmmac)
            echo zc ;;
        igb|idpf|iavf|ixgbevf|bnxt_en|virtio_net|mlx4_en|ena|qede|nfp|sfc|veth|tun|thunder_nicvf|enetc|mvneta|mvpp2|fec|tsnep|lan743x)
            echo native ;;
        *) echo "" ;;
    esac
}

phase_a_nic() {
    sub "A-06 NIC 一覧・ドライバ・リンク・PTP タイムスタンプ能力・AF_XDP 判断材料"
    if ! has_cmd ethtool; then
        log "  ethtool が未導入のため、ドライバ・PTP能力の詳細はフェーズB（依存導入）の後に再確認します。"
        NEED_RECHECK_NIC=1
        ip -br link 2>/dev/null | sed 's/^/  /'
        return
    fi
    NEED_RECHECK_NIC=0
    local n ifn mac state speed drv drvver fw bus pci ptpclk ts hw_cnt=0 sw_only_cnt=0
    local phys_cnt=0 tenG_cnt=0 zc_cnt=0 native_cnt=0 unknown_cnt=0
    local hw_list=() sw_list=()
    for n in /sys/class/net/*; do
        ifn=$(basename "$n")
        [ "$ifn" = "lo" ] && continue
        [ -e "$n/device" ] || continue      # 仮想インターフェースは対象外
        phys_cnt=$((phys_cnt + 1))
        mac=$(cat "$n/address" 2>/dev/null)
        state=$(cat "$n/operstate" 2>/dev/null)
        speed=$(cat "$n/speed" 2>/dev/null || echo "?")
        [ "${speed:-}" = "-1" ] && speed="?"
        drv=$(ethtool -i "$ifn" 2>/dev/null | sed -n 's/^driver: //p')
        drvver=$(ethtool -i "$ifn" 2>/dev/null | sed -n 's/^version: //p')
        fw=$(ethtool -i "$ifn" 2>/dev/null | sed -n 's/^firmware-version: //p')
        bus=$(ethtool -i "$ifn" 2>/dev/null | sed -n 's/^bus-info: //p')
        pci=""
        if has_cmd lspci && [ -n "$bus" ]; then pci=$(lspci -s "$bus" 2>/dev/null | cut -d' ' -f2-); fi
        log ""
        log "  [${ifn}]"
        kv "  MACアドレス" "$mac"
        kv "  デバイス" "${pci:-不明} (${bus:-?})"
        kv "  ドライバ / 版" "${drv:-不明} / ${drvver:-?}"
        kv "  ファームウェア" "${fw:-?}"
        kv "  リンク状態 / 速度" "${state} / ${speed} Mb/s"
        if ethtool "$ifn" 2>/dev/null | sed -n '/Supported link modes/,/Supported pause/p' | grep -q '10000base' \
           || { [ "$speed" != "?" ] && [ "$speed" -ge 10000 ] 2>/dev/null; }; then
            kv "  10GbE 対応" "あり"
            tenG_cnt=$((tenG_cnt + 1))
        else
            kv "  10GbE 対応" "確認できず"
        fi
        # PTP タイムスタンプ能力（ethtool -T）
        ts=$(ethtool -T "$ifn" 2>/dev/null)
        ptpclk=$(printf '%s\n' "$ts" | sed -n 's/^PTP Hardware Clock:[[:space:]]*//p')
        if printf '%s\n' "$ts" | grep -q 'hardware-transmit' && printf '%s\n' "$ts" | grep -q 'hardware-receive' \
           && [ -n "$ptpclk" ] && [ "$ptpclk" != "none" ]; then
            kv "  PTPタイムスタンプ" "ハードウェア対応（PHC: /dev/ptp${ptpclk}）"
            hw_cnt=$((hw_cnt + 1)); hw_list+=("$ifn")
        elif printf '%s\n' "$ts" | grep -q 'software-receive'; then
            kv "  PTPタイムスタンプ" "ソフトウェアのみ（ハードウェア非対応）"
            sw_only_cnt=$((sw_only_cnt + 1)); sw_list+=("$ifn")
        else
            kv "  PTPタイムスタンプ" "取得できず"
        fi
        # AF_XDP 判断材料
        case "$(xdp_class "$drv")" in
            zc)     kv "  AF_XDP（ドライバ名から判断）" "ネイティブXDP＋ゼロコピー対応ドライバ"; zc_cnt=$((zc_cnt + 1)) ;;
            native) kv "  AF_XDP（ドライバ名から判断）" "ネイティブXDP対応（ゼロコピーは非対応または限定的）"; native_cnt=$((native_cnt + 1)) ;;
            *)      kv "  AF_XDP（ドライバ名から判断）" "不明（汎用SKBモードのみの可能性）"; unknown_cnt=$((unknown_cnt + 1)) ;;
        esac
    done
    log ""
    kv "物理NIC数" "$phys_cnt"
    kv "10GbE 対応ポート数" "$tenG_cnt"

    # 物理ポート数（メディア2＋制御1）
    if [ "$phys_cnt" -ge 3 ]; then
        record PASS A-06 "物理NICポート数" "${phys_cnt}ポート（メディア2＋制御1 以上）" "CON-HW-02, CON-HW-03"
    else
        record FAIL A-06 "物理NICポート数" "${phys_cnt}ポート。メディア用2＋制御用1の計3ポート以上が必要" "CON-HW-02, CON-HW-03"
    fi
    # 10GbE ポート数（SFP+ モジュール未挿入では判別できない場合があるため WARN 止まり）
    if [ "$tenG_cnt" -ge 2 ]; then
        record PASS A-07 "10GbEポート" "${tenG_cnt}ポート" "CON-HW-02"
    else
        record WARN A-07 "10GbEポート" "10GbE対応を確認できたのは${tenG_cnt}ポート（SFP+未挿入だと判別できない場合あり。実機で確認を）" "CON-HW-02"
    fi
    # PTP ハードウェアタイムスタンプ
    if [ "$hw_cnt" -ge 1 ]; then
        record PASS A-08 "PTPタイムスタンプ" "ハードウェア対応: ${hw_list[*]}${sw_list[*]:+ / ソフトウェアのみ: ${sw_list[*]}}" "CON-HW-05, NFR-PER-04, 付録A-3"
    else
        record WARN A-08 "PTPタイムスタンプ" "全NICがソフトウェアタイムスタンプのみ（CON-HW-05で許容。精度はミリ秒オーダー）" "CON-HW-05, NFR-PER-04, 付録A-3"
    fi
    # AF_XDP（メディア用に2ポート必要）
    if [ "$zc_cnt" -ge 2 ]; then
        record PASS A-09 "AF_XDP対応ドライバ" "ゼロコピー対応ドライバのNICが${zc_cnt}ポート" "CON-HW-04, CON-DEV-02"
    elif [ $((zc_cnt + native_cnt + unknown_cnt)) -ge 2 ]; then
        record WARN A-09 "AF_XDP対応ドライバ" "ゼロコピー対応と判断できるNICが${zc_cnt}ポート（native=${native_cnt}, 不明=${unknown_cnt}）。性能不足の可能性" "CON-HW-04, CON-DEV-02"
    else
        record FAIL A-09 "AF_XDP対応ドライバ" "AF_XDP に使えるNICが2ポート未満" "CON-HW-04, CON-DEV-02"
    fi
}

RENDER_NODE=""
phase_a_gpu() {
    sub "A-10 GPU と VAAPI"
    if has_cmd lspci; then
        lspci 2>/dev/null | grep -i -E 'vga|display|3d controller' | sed 's/^/  GPU: /'
    fi
    RENDER_NODE=$(ls /dev/dri/renderD* 2>/dev/null | head -n1)
    if [ -z "$RENDER_NODE" ]; then
        ls -l /dev/dri 2>/dev/null | sed 's/^/  /'
        record FAIL A-10 "GPUデバイス" "/dev/dri/renderD* が存在しない。GPUオフロード不可" "CON-HW-08, FR-CMP-07"
        NEED_RECHECK_GPU=0
        return
    fi
    kv "レンダーノード" "$RENDER_NODE"
    ls -l /dev/dri 2>/dev/null | sed 's/^/  /'
    if ! has_cmd vainfo; then
        log "  vainfo が未導入のため、VAAPI の詳細はフェーズB（依存導入）の後に再確認します。"
        NEED_RECHECK_GPU=1
        return
    fi
    NEED_RECHECK_GPU=0
    record PASS A-10 "GPUデバイス" "${RENDER_NODE} が存在" "CON-HW-08"
    local vi
    vi=$(vainfo --display drm --device "$RENDER_NODE" 2>&1)
    printf '%s\n' "$vi" | sed 's/^/  vainfo: /'
    if printf '%s\n' "$vi" | grep -E 'VAProfileH264(Main|High|ConstrainedBaseline)' | grep -q -E 'VAEntrypointEncSlice(LP)?'; then
        record PASS A-11 "VAAPI H.264エンコード" "VAProfileH264 の EncSlice/EncSliceLP を確認" "CON-HW-08, IF-RTC-03, FR-CMP-07"
    else
        record FAIL A-11 "VAAPI H.264エンコード" "VAAPI で H.264 エンコードのエントリポイントが見つからない" "CON-HW-08, IF-RTC-03, FR-CMP-07"
    fi
    if printf '%s\n' "$vi" | grep -q 'VAEntrypointVideoProc'; then
        record PASS A-12 "VAAPI映像処理(VPP)" "VAEntrypointVideoProc を確認（スケーリング・合成のGPU処理）" "CON-HW-08, FR-CMP-01"
    else
        record FAIL A-12 "VAAPI映像処理(VPP)" "VAEntrypointVideoProc が見つからない（GPUでのスケーリング不可）" "CON-HW-08, FR-CMP-01"
    fi
}

phase_a_hugepages() {
    sub "A-13 hugepages（読み取りのみ。設定は変更しない）"
    grep -E '^(HugePages_Total|HugePages_Free|Hugepagesize)' /proc/meminfo | sed 's/^/  /'
    local d
    for d in /sys/kernel/mm/hugepages/hugepages-*; do
        [ -d "$d" ] && kv "$(basename "$d")" "nr=$(cat "$d/nr_hugepages") free=$(cat "$d/free_hugepages")"
    done
    local total
    total=$(awk '/^HugePages_Total:/{print $2}' /proc/meminfo)
    if [ "${total:-0}" -gt 0 ]; then
        record PASS A-13 "hugepages" "確保済み ${total} ページ" "付録E-2, 付録E-5"
    else
        record WARN A-13 "hugepages" "未確保（0）。本番セットアップ（ステップ7、付録E-5）で設定する。現時点で問題なし" "付録E-2, 付録E-5"
    fi
}

INTERNET_OK=0
phase_a_internet() {
    sub "A-14 インターネット到達性（構築時のみ。制御用NIC経由）"
    local route dev code
    route=$(ip route get 1.1.1.1 2>/dev/null | head -n1)
    dev=$(printf '%s\n' "$route" | sed -n 's/.* dev \([^ ]*\).*/\1/p')
    kv "外向き経路" "${route:-なし}"
    kv "使用インターフェース" "${dev:-不明}"
    if getent hosts github.com >/dev/null 2>&1; then kv "DNS（github.com）" "解決可"; else kv "DNS（github.com）" "解決不可"; fi
    code=""
    if has_cmd curl; then
        code=$(curl -sS -o /dev/null -w '%{http_code}' --max-time 15 https://github.com 2>/dev/null)
    elif has_cmd wget; then
        wget -q --spider --timeout=15 https://github.com 2>/dev/null && code=200
    fi
    kv "HTTPS（github.com）" "${code:-接続不可}"
    if [ -n "$code" ] && [ "$code" != "000" ]; then
        INTERNET_OK=1
        record PASS A-14 "インターネット到達性" "github.com へHTTPS到達可（経由: ${dev:-不明}）" "CON-OPS-06, NFR-SEC-04"
    else
        INTERNET_OK=0
        record FAIL A-14 "インターネット到達性" "github.com へ到達できない。フェーズB〜Fのソース取得が不可" "CON-OPS-06, NFR-SEC-04"
    fi
}

# ユニットが存在すれば "active=… enabled=…" を、無ければ空を返す
unit_state() {
    local unit="$1.service"
    if systemctl list-unit-files "$unit" 2>/dev/null | grep -q "^${unit}"; then
        printf 'active=%s enabled=%s' "$(systemctl is-active "$unit" 2>/dev/null)" "$(systemctl is-enabled "$unit" 2>/dev/null)"
    fi
}

phase_a_timesync() {
    sub "A-15 時刻同期デーモン（検出のみ。停止・無効化はステップ7の本番セットアップで行う）"
    if ! has_cmd systemctl; then
        record WARN A-15 "時刻同期デーモン" "systemctl が無く検出できない" "NFR-DEP-11, 付録A-3"
        return
    fi
    local s st pkg found=() other=()
    # NFR-DEP-11 の対象（どちらが入っているかは導入イメージにより異なる。付録F-4）
    for s in systemd-timesyncd chrony; do
        if dpkg-query -W -f='${Status}' "$s" 2>/dev/null | grep -q 'install ok installed'; then pkg="導入済み"; else pkg="未導入"; fi
        st=$(unit_state "$s")
        if [ -n "$st" ]; then
            kv "$s" "パッケージ=${pkg} ${st}"
            found+=("${s}（${st}）")
        else
            kv "$s" "パッケージ=${pkg} ユニットなし"
        fi
    done
    kv "timedatectl NTP（NTPサービス有効）" "$(timedatectl show -p NTP --value 2>/dev/null || echo 不明)"
    kv "timedatectl NTPSynchronized" "$(timedatectl show -p NTPSynchronized --value 2>/dev/null || echo 不明)"
    # 参考: NFR-DEP-11 の対象外だが、システムクロックを操作しうるもの
    for s in ntp ntpsec openntpd; do
        st=$(unit_state "$s")
        if [ -n "$st" ]; then kv "参考: ${s}" "$st"; other+=("${s}（${st}）"); fi
    done
    if [ ${#found[@]} -gt 0 ]; then
        record PASS A-15 "時刻同期デーモン" "検出: ${found[*]}。ステップ7で停止・無効化の対象（本スクリプトは停止しない）${other[*]:+。対象外の時刻同期デーモンも検出: ${other[*]}}" "NFR-DEP-11, 付録A-3"
    else
        record PASS A-15 "時刻同期デーモン" "systemd-timesyncd・chrony とも未導入（停止の対象なし）${other[*]:+。対象外の時刻同期デーモンを検出: ${other[*]}}" "NFR-DEP-11, 付録A-3"
    fi
}

phase_a_reference() {
    sub "参考情報（判定対象外。ステップ3・7の設計材料。設定は変更しない）"
    local s st
    for s in avahi-daemon NetworkManager systemd-networkd; do
        st=$(unit_state "$s")
        kv "${s}" "${st:-未導入}"
    done
    kv "netplan 設定ファイル" "$(ls /etc/netplan 2>/dev/null | tr '\n' ' ')"
    kv "Secure Boot" "$(mokutil --sb-state 2>/dev/null || echo '不明（mokutil 未導入）')"
    kv "apt の linuxptp 候補版" "$(apt-cache policy linuxptp 2>/dev/null | sed -n 's/^[[:space:]]*Candidate:[[:space:]]*//p')"
    kv "IOMMU" "$(ls /sys/kernel/iommu_groups 2>/dev/null | wc -l) グループ"
    kv "カーネルコマンドライン" "$(cat /proc/cmdline)"
}

phase_header "フェーズA：環境情報の収集（読み取りのみ・変更なし）" \
    "OS・カーネル、CPU（P-core/E-core構成）、メモリ、ディスク（必要容量の見積もり）、NIC（ドライバ・" \
    "リンク・PTPタイムスタンプ能力・AF_XDP判断材料）、GPU/VAAPI、hugepages、インターネット到達性、" \
    "時刻同期デーモン（検出のみ）を確認します。この段階では何も変更しません。"
phase_a_os
phase_a_cpu
phase_a_mem
phase_a_disk
phase_a_nic
phase_a_gpu
phase_a_hugepages
phase_a_internet
phase_a_timesync
phase_a_reference

if [ "$INFO_ONLY" -eq 1 ]; then
    [ "$NEED_RECHECK_NIC" -eq 1 ] && record SKIP A-06 "NIC詳細" "ethtool 未導入のため確認できない（--info-only のため導入しない）" "CON-HW-02〜05"
    [ "$NEED_RECHECK_GPU" -eq 1 ] && record SKIP A-11 "VAAPI" "vainfo 未導入のため確認できない（--info-only のため導入しない）" "CON-HW-08"
fi

# =============================================================================
# フェーズB：依存パッケージの導入
# =============================================================================
APT_OK=0
# MTL（doc/build.md 1.1.1、doc/xdp.md、script/build_ebpf_xdp.sh の前提確認より）
PKGS_MTL=(git gcc g++ meson ninja-build python3 python3-pyelftools pkg-config libnuma-dev libjson-c-dev
          libpcap-dev libgtest-dev libssl-dev systemtap-sdt-dev llvm clang flex byacc)
PKGS_XDP=(make m4 zlib1g-dev libelf-dev libcap-ng-dev libcap2-bin gcc-multilib wget unzip)
# FFmpeg（x86 アセンブラ、VAAPI、DRM、Opus）
PKGS_FFMPEG=(nasm libva-dev libdrm-dev libopus-dev)
# 検証用ツール（NIC・GPU の確認）
PKGS_TOOLS=(ethtool pciutils iproute2 curl ca-certificates xz-utils tar vainfo)
# VAAPI ドライバ（Intel iHD）。non-free 版（multiverse）を優先し、無ければフリー版
PKGS_VA_PREF=(intel-media-va-driver-non-free)
PKGS_VA_FALLBACK=(intel-media-va-driver)

apt_install() {
    # --no-remove: 何かを削除する必要が生じた場合は即中止する（既存パッケージの削除禁止）
    # バージョン指定をしないため、ダウングレードは発生しない
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-remove --no-install-recommends "$@"
}

phase_b() {
    phase_header "フェーズB：依存パッケージの導入" \
        "MTL・DPDK・xdp-tools・FFmpeg・linuxptp のビルドに必要なパッケージと、" \
        "検証用ツール（ethtool、vainfo 等）を apt で導入します。" \
        "既存パッケージの削除・ダウングレードは行いません（apt-get --no-remove）。"
    if [ "$INTERNET_OK" -ne 1 ]; then
        log "  インターネット到達性がないため試行のみ行います。"
    fi
    if ! run_step apt-update apt-get update; then
        record FAIL B-01 "apt-get update" "パッケージ一覧を取得できない" "CON-OPS-06"
    else
        record PASS B-01 "apt-get update" "成功" "CON-OPS-06"
    fi

    local all=("${PKGS_MTL[@]}" "${PKGS_XDP[@]}" "${PKGS_FFMPEG[@]}" "${PKGS_TOOLS[@]}")
    local failed=() p av_usr0 av_usr1
    av_usr0=$(avail_mb /usr)
    kv "/usr の空き（導入前）" "$(fmt_gib "$av_usr0") GiB（依存パッケージの必要見込み $(fmt_gib "$EST_APT_MB") GiB）"
    if ! run_step apt-install-bulk apt_install "${all[@]}"; then
        log "  一括導入に失敗したため、1つずつ導入して失敗したパッケージを特定します。"
        for p in "${all[@]}"; do
            run_step "apt-install-${p}" apt_install "$p" >/dev/null || failed+=("$p")
        done
    fi
    av_usr1=$(avail_mb /usr)
    DISK_ROWS+=("B  依存パッケージ（/usr 側）|${EST_APT_MB}|$((av_usr0 - av_usr1))|${av_usr1}")
    kv "apt による増加（/usr 側、実測）" "$(fmt_gib $((av_usr0 - av_usr1))) GiB ／ 残り $(fmt_gib "$av_usr1") GiB"
    if [ ${#failed[@]} -eq 0 ]; then
        APT_OK=1
        record PASS B-02 "依存パッケージ導入" "${#all[@]} パッケージ導入済み" "NFR-DEP-04, CON-SW-07"
    else
        local note=""
        if [ "${av_usr1:-0}" -lt 512 ]; then
            note="。/usr の空きが $(fmt_gib "$av_usr1") GiB しかなく、容量不足の可能性"
            DISK_SHORT+=("B  依存パッケージ: /usr の空き $(fmt_gib "$av_usr1") GiB（必要見込み $(fmt_gib "$EST_APT_MB") GiB）")
        fi
        record FAIL B-02 "依存パッケージ導入" "導入できない: ${failed[*]}${note}" "NFR-DEP-04, CON-SW-07"
    fi

    local va_installed=""
    if run_step apt-install-va-nonfree apt_install "${PKGS_VA_PREF[@]}"; then
        va_installed="${PKGS_VA_PREF[*]}"
    elif run_step apt-install-va-free apt_install "${PKGS_VA_FALLBACK[@]}"; then
        va_installed="${PKGS_VA_FALLBACK[*]}"
    fi
    if [ -n "$va_installed" ]; then
        record PASS B-03 "VAAPIドライバ" "${va_installed} を導入" "CON-HW-08"
    else
        record WARN B-03 "VAAPIドライバ" "intel-media-va-driver を導入できない（Intel以外のGPUなら別ドライバが必要）" "CON-HW-08"
    fi

    sub "導入済みパッケージとバージョン（記録用、CON-SW-07）"
    dpkg-query -W -f='  ${Package} ${Version} [${db:Status-Abbrev}]\n' \
        "${all[@]}" "${PKGS_VA_PREF[@]}" "${PKGS_VA_FALLBACK[@]}" 2>/dev/null
    kv "gcc" "$(gcc --version 2>/dev/null | head -n1)"
    kv "clang" "$(clang --version 2>/dev/null | head -n1)"
    kv "meson" "$(meson --version 2>/dev/null)"
    kv "ninja" "$(ninja --version 2>/dev/null)"
    kv "python3" "$(python3 --version 2>/dev/null)"
    kv "nasm" "$(nasm -v 2>/dev/null)"
}

# =============================================================================
# フェーズC：MTL のビルド（xdp-tools/libbpf → DPDK＋MTLパッチ → MTL）
# =============================================================================

# 注意: 以下のビルド関数は `if run_step ...` の文脈で呼ばれるため、bash の仕様上
#       関数内で set -e を使っても効かない。各行で明示的に失敗を返す。
build_xdp_libs() {
    clone_pinned "$XDPTOOLS_REPO" "$XDPTOOLS_TAG" "$XDPTOOLS_COMMIT" "${SRC_DIR}/xdp-tools" || return 1
    # 上流スクリプトと同じく、固定版 libbpf を xdp-tools の lib/libbpf に配置して使う
    rm -rf "${SRC_DIR}/xdp-tools/lib/libbpf"
    clone_pinned "$LIBBPF_REPO" "$LIBBPF_TAG" "$LIBBPF_COMMIT" "${SRC_DIR}/xdp-tools/lib/libbpf" || return 1
    cd "${SRC_DIR}/xdp-tools" || return 1
    FORCE_SUBDIR_LIBBPF=1 ./configure || return 1
    # 回避策(1)（冒頭「ビルド上の回避策」）: libbpf だけに効く EXTRA_CFLAGS で渡す。
    #   configure の後で設定し、configure の機能検出には影響させない。
    #   run_step のサブシェル内なので、他のビルド（DPDK・MTL 等）には影響しない。
    export EXTRA_CFLAGS="$LIBBPF_EXTRA_CFLAGS"
    echo "EXTRA_CFLAGS=${EXTRA_CFLAGS}（libbpf のみに適用。CON-SW-07）"
    if ! make -j"$NPROC"; then
        # 最初のエラーで止まるため、-Werror で止まる警告を一度の実行で網羅できるよう
        # 残りもコンパイルしてログに残す（判定には使わない）
        echo "=== 診断: make -k で残りのエラーも収集する（判定には使わない） ==="
        make -k -j"$NPROC"
        return 1
    fi
    make install PREFIX="$PREFIX" LIBDIR="${PREFIX}/lib" || return 1
    cd lib/libbpf/src || return 1
    make -j"$NPROC" || return 1
    make install PREFIX="$PREFIX" LIBDIR="${PREFIX}/lib" || return 1
}

build_dpdk() {
    # shellcheck disable=SC1091
    . "${SRC_DIR}/mtl/versions.env" || return 1
    echo "MTL versions.env: DPDK_VER=${DPDK_VER}"
    if [ "v${DPDK_VER}" != "$DPDK_TAG" ]; then
        echo "ERROR: MTL が要求する DPDK 版（v${DPDK_VER}）と固定値（${DPDK_TAG}）が一致しない"
        return 1
    fi
    clone_pinned "$DPDK_REPO" "$DPDK_TAG" "$DPDK_COMMIT" "${SRC_DIR}/dpdk" || return 1
    cd "${SRC_DIR}/dpdk" || return 1
    # 上流手順（doc/build.md 2.2）: MTL 同梱パッチを git am で適用
    git "${GIT_ID[@]}" am "${SRC_DIR}/mtl/patches/dpdk/${DPDK_VER}/"*.patch || return 1
    git log --oneline -n 12
    meson setup build --prefix="$PREFIX" --libdir=lib || return 1
    ninja -C build -j"$NPROC" || return 1
    ninja -C build install || return 1
}

build_mtl() {
    cd "${SRC_DIR}/mtl" || return 1
    # 回避策(2)（冒頭「ビルド上の回避策」）: build.sh の meson setup が環境変数を
    #   c_args / cpp_args として取り込む。run_step のサブシェル内なので他のビルドには影響しない。
    export CFLAGS="$MTL_EXTRA_CFLAGS" CXXFLAGS="$MTL_EXTRA_CFLAGS"
    echo "CFLAGS=${CFLAGS} CXXFLAGS=${CXXFLAGS}（MTL のみに適用。CON-SW-07）"
    # 上流手順（doc/build.md 3）: ./build.sh。MTL_INSTALL_PREFIX で導入先を専用 prefix にする
    MTL_INSTALL_PREFIX="$PREFIX" ./build.sh release || return 1
}

# MTL のビルドが失敗した場合の診断（判定には使わない）。
#   build.sh は最初のエラーで止まるため、-Werror で止まる警告が他にもあるかが分からない。
#   構成済みのビルドディレクトリで ninja -k 0 を実行して残りのファイルもコンパイルし、
#   エラーをすべてログに残す。次の回避策の判断を一度の実行で行えるようにするため。
mtl_collect_diag() {
    local d found=0
    for d in build build/app build/plugins build/ld_preload build/manager tests/tools/RxTxApp/build; do
        [ -f "${SRC_DIR}/mtl/${d}/build.ninja" ] || continue
        found=1
        echo "=== ninja -k 0: ${d} ==="
        ninja -C "${SRC_DIR}/mtl/${d}" -k 0
    done
    [ "$found" -eq 1 ] || echo "構成済みのビルドディレクトリが無い（meson setup の段階で失敗している）"
    return 0
}

# -----------------------------------------------------------------------------
# 開発ライブラリのリンク確認（C-06・C-07・D-06・D-07。ステップ0 追補3）
#   本システムは libmtl と FFmpeg のライブラリを自前のプロセスから直接使う（付録B v4.3）。
#   確認すべきは「CLI が動くこと」ではなく「自前のプロセスからリンクできること」である。
#   そこで、ステップ1・2で最初に必要になる API を呼ぶ最小の C ソースを用意し、
#   pkg-config の指定どおりにコンパイル・リンクできることを確かめる。
#   生成した実行ファイルは実行しない（GPU・NIC の無い VM でも判定できる）。
#   ソース中の設定値（1080i59.94、ST2022-7 の 2 ポート、L24・8ch・125µs 等）は、API と
#   構造体メンバの存在をコンパイラに確かめさせるための仮の値であり、ステップ1の設計ではない。
# -----------------------------------------------------------------------------
LINKCHECK_DIR="${WORK_TMP}/linkcheck"

# libmtl を使う最小ソース（C-07）。ヘッダ名は pkg-config mtl の Cflags
# （-I<includedir> -I<includedir>/mtl）で解決させ、Cflags の正しさも併せて確かめる。
write_mtl_linkcheck_src() {
    cat >"$1" <<'EOF'
/* MultiViewer verify-environment.sh C-07: libmtl のリンク確認用（実行しない） */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <mtl_api.h>
#include <st_pipeline_api.h>
#include <st30_pipeline_api.h>

int main(int argc, char** argv) {
  /* 誤って実行されても何もしない */
  if (argc != 2 || strcmp(argv[1], "--really-run") != 0) {
    puts("link check only");
    return 0;
  }

  /* MTL の初期化: A系・B系の 2 ポート、AF_XDP（CON-HW-04） */
  struct mtl_init_params p;
  memset(&p, 0, sizeof(p));
  p.num_ports = 2;
  p.pmd[MTL_PORT_P] = MTL_PMD_NATIVE_AF_XDP;
  p.pmd[MTL_PORT_R] = MTL_PMD_NATIVE_AF_XDP;
  snprintf(p.port[MTL_PORT_P], sizeof(p.port[MTL_PORT_P]), "%s", "native_af_xdp:a0");
  snprintf(p.port[MTL_PORT_R], sizeof(p.port[MTL_PORT_R]), "%s", "native_af_xdp:b0");
  mtl_handle mt = mtl_init(&p);
  if (!mt) return 1;
  if (mtl_start(mt) < 0) return 1;

  /* 映像: ST 2110-20 を st20p で受信。1080i59.94 をフィールド単位で（付録B v4.3）、
     ST2022-7 は num_port=2（FR-VID-02） */
  struct st20p_rx_ops v;
  memset(&v, 0, sizeof(v));
  v.name = "linkcheck-video";
  v.port.num_port = 2;
  v.port.udp_port[MTL_SESSION_PORT_P] = 20000;
  v.port.udp_port[MTL_SESSION_PORT_R] = 20000;
  v.port.payload_type = 96;
  v.width = 1920;
  v.height = 1080;
  v.fps = ST_FPS_P59_94;
  v.interlaced = true;
  v.transport_fmt = ST20_FMT_YUV_422_10BIT;
  v.output_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  v.device = ST_PLUGIN_DEVICE_AUTO;
  v.framebuff_cnt = 3;
  st20p_rx_handle vrx = st20p_rx_create(mt, &v);
  if (vrx) {
    struct st_frame* f = st20p_rx_get_frame(vrx);
    if (f) {
      /* フィールドの高さ・第2フィールドかどうか・RTP タイムスタンプ（FR-CMP-07, FR-CMP-08） */
      printf("height=%u second_field=%d rtp_timestamp=%u\n", f->height, (int)f->second_field,
             f->rtp_timestamp);
      st20p_rx_put_frame(vrx, f);
    }
    st20p_rx_free(vrx);
  }

  /* 音声: ST 2110-30 を st30p で受信。L24・8ch・48kHz・125µs（IF-AUD-01, IF-AUD-04）、
     ST2022-7 は num_port=2（FR-AUD-02） */
  struct st30p_rx_ops a;
  memset(&a, 0, sizeof(a));
  a.name = "linkcheck-audio";
  a.port.num_port = 2;
  a.port.udp_port[MTL_SESSION_PORT_P] = 30000;
  a.port.udp_port[MTL_SESSION_PORT_R] = 30000;
  a.port.payload_type = 97;
  a.fmt = ST30_FMT_PCM24;
  a.channel = 8;
  a.sampling = ST30_SAMPLING_48K;
  a.ptime = ST30_PTIME_125US;
  a.framebuff_cnt = 3;
  int pkt = st30_get_packet_size(a.fmt, a.ptime, a.sampling, a.channel);
  a.framebuff_size = (uint32_t)(pkt > 0 ? pkt * 8 : 0);
  st30p_rx_handle arx = st30p_rx_create(mt, &a);
  if (arx) {
    struct st30_frame* af = st30p_rx_get_frame(arx);
    if (af) {
      printf("audio data_size=%zu rtp_timestamp=%u\n", af->data_size, af->rtp_timestamp);
      st30p_rx_put_frame(arx, af);
    }
    st30p_rx_free(arx);
  }

  mtl_stop(mt);
  mtl_uninit(mt);
  return 0;
}
EOF
}

# FFmpeg のライブラリを使う最小ソース（D-07）。付録B の「映像・音声処理層」に挙げた
# libavcodec（h264_vaapi、Opus）、libavutil（VAAPI ハードウェアコンテキスト）、
# libavformat（配信出力）の API を呼ぶ。
write_av_linkcheck_src() {
    cat >"$1" <<'EOF'
/* MultiViewer verify-environment.sh D-07: FFmpeg ライブラリのリンク確認用（実行しない） */
#include <stdio.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>

int main(int argc, char** argv) {
  /* 誤って実行されても何もしない */
  if (argc != 2 || strcmp(argv[1], "--really-run") != 0) {
    puts("link check only");
    return 0;
  }

  printf("libavcodec %u / libavformat %u / libavutil %u\n", avcodec_version(),
         avformat_version(), avutil_version());

  /* libavcodec: H.264（VAAPI、Bフレームなし。IF-RTC-03）と Opus（IF-RTC-04） */
  const AVCodec* h264 = avcodec_find_encoder_by_name("h264_vaapi");
  const AVCodec* opus = avcodec_find_encoder_by_name("libopus");
  if (h264) {
    AVCodecContext* c = avcodec_alloc_context3(h264);
    if (c) {
      c->max_b_frames = 0;
      avcodec_free_context(&c);
    }
  }

  /* libavutil: VAAPI ハードウェアコンテキスト（CON-HW-08） */
  enum AVHWDeviceType t = av_hwdevice_find_type_by_name("vaapi");
  AVBufferRef* dev = NULL;
  if (t != AV_HWDEVICE_TYPE_NONE &&
      av_hwdevice_ctx_create(&dev, t, "/dev/dri/renderD128", NULL, 0) == 0) {
    AVHWDeviceContext* hw = (AVHWDeviceContext*)dev->data;
    AVVAAPIDeviceContext* va = hw->hwctx;
    printf("vaapi display=%p\n", (void*)va->display);
    av_buffer_unref(&dev);
  }

  /* libavformat: 出力コンテキスト（配信出力） */
  avformat_network_init();
  AVFormatContext* fc = NULL;
  if (avformat_alloc_output_context2(&fc, NULL, "rtsp", "rtsp://127.0.0.1:8554/linkcheck") >= 0) {
    avformat_free_context(fc);
  }
  avformat_network_deinit();

  printf("%s / %s\n", h264 ? h264->name : "-", opus ? opus->name : "-");
  return 0;
}
EOF
}

# link_check <ソース> <出力> <pkg-config のモジュール...>
#   pkg-config の指定でコンパイル・リンクだけを行う（生成物は実行しない）。run_step から呼ぶ。
#   コンパイラの警告は致命エラーにしない（警告の件数は呼び出し側で表示する）。
link_check() {
    local src=$1 out=$2 flags; shift 2
    echo "gcc: $(gcc --version 2>/dev/null | head -n1)"
    flags=$(pkg-config --cflags --libs "$@") || { echo "ERROR: pkg-config --cflags --libs $* が失敗"; return 1; }
    echo "pkg-config --cflags --libs $*: ${flags}"
    echo "+ gcc -Wall -Wextra -o ${out} ${src} ${flags} ${RPATH_FLAGS}"
    # shellcheck disable=SC2086  # pkg-config の出力と RPATH_FLAGS は空白で区切って渡す
    gcc -Wall -Wextra -o "$out" "$src" $flags $RPATH_FLAGS || return 1
    echo "=== 生成物の動的リンク情報（readelf -d。実行はしない）==="
    readelf -d "$out" 2>/dev/null | grep -E 'NEEDED|RPATH|RUNPATH'
    return 0
}

# 直前の link_check のログから、コンパイラ警告の件数と、リンクされたライブラリを表示する
show_link_result() {
    local lf=$1 pat=$2
    kv "コンパイラ警告" "$(grep -c ': warning:' "$lf" 2>/dev/null) 件"
    kv "リンクされたライブラリ" "$(grep 'NEEDED' "$lf" 2>/dev/null | grep -o -E '\[[^]]+\]' | tr -d '[]' | grep -E "$pat" | tr '\n' ' ')"
}

phase_c() {
    phase_header "フェーズC：MTL（Media Transport Library）のビルド" \
        "上流の公式手順（doc/build.md、doc/xdp.md）に従い、次の順でビルドします。" \
        "  1) xdp-tools ${XDPTOOLS_TAG} / libbpf ${LIBBPF_TAG}（AF_XDP 用）" \
        "  2) DPDK ${DPDK_TAG} に MTL 同梱パッチを適用してビルド" \
        "  3) MTL ${MTL_TAG}（${MTL_COMMIT:0:12}）" \
        "続けて、自前の受信プロセスから libmtl を使えるかを確認します（C-06 開発構成、" \
        "C-07 st20p/st30p を呼ぶ最小ソースのコンパイル・リンク。実行はしません）。" \
        "Ubuntu 26.04（GCC 15 / glibc 2.43）向けに、ビルドフラグの調整だけの回避策を適用します" \
        "（スクリプト冒頭「ビルド上の回避策」、CON-SW-07）。" \
        "成果物は ${PREFIX} にのみ置きます。所要時間の目安: 15〜40分。"
    setup_build_env
    kv "回避策(1) libbpf" "EXTRA_CFLAGS=\"${LIBBPF_EXTRA_CFLAGS}\""
    kv "回避策(2) MTL" "CFLAGS/CXXFLAGS=\"${MTL_EXTRA_CFLAGS}\""
    kv "gcc" "$(gcc --version 2>/dev/null | head -n1)"
    kv "glibc" "$(ldd --version 2>/dev/null | head -n1)"
    local rc cats

    sub "C-01 MTL ソース取得"
    if run_step mtl-clone clone_pinned "$MTL_REPO" "$MTL_TAG" "$MTL_COMMIT" "${SRC_DIR}/mtl"; then
        record PASS C-01 "MTLソース取得" "${MTL_TAG} = ${MTL_COMMIT:0:12}（固定値と一致）" "NFR-DEP-09, CON-SW-07"
        sed 's/^/  versions.env: /' "${SRC_DIR}/mtl/versions.env" | grep -E 'DPDK_VER|XDP_TOOLS_VER|EBPF_VER|FFMPEG_VERSION'
    else
        record FAIL C-01 "MTLソース取得" "取得できない、またはコミットが固定値と不一致" "NFR-DEP-09, CON-SW-07"
        record SKIP C-02 "xdp-tools/libbpf" "MTLソースがないため未実施" "CON-HW-04"
        record SKIP C-03 "DPDK" "MTLソースがないため未実施" "付録B"
        record SKIP C-04 "MTLビルド" "MTLソースがないため未実施" "付録B, CON-SW-06"
        record SKIP C-05 "MtlManager" "MTLソースがないため未実施" "付録E-1, 付録E-2"
        record SKIP C-06 "MTL開発構成" "MTLソースがないため未実施" "付録B"
        record SKIP C-07 "libmtlリンク確認" "MTLソースがないため未実施" "付録B"
        return
    fi

    sub "C-02 xdp-tools / libbpf"
    run_build "C  xdp-tools / libbpf" "$EST_XDP_PEAK_MB" "$FLOOR_SMALL_MB" xdp-tools build_xdp_libs
    rc=$?
    if [ "$rc" -eq 0 ]; then
        local vx vb
        vx=$(pkg-config --modversion libxdp 2>/dev/null); vb=$(pkg-config --modversion libbpf 2>/dev/null)
        kv "libxdp" "${vx:-未検出}"; kv "libbpf" "${vb:-未検出}"
        kv "残った警告（致命化しないもの、上位5種）" "$(grep -h -o -E '\[-W[A-Za-z0-9_=-]+\]' "${BUILD_LOG_DIR}/xdp-tools.log" 2>/dev/null | sort | uniq -c | sort -rn | head -n 5 | tr -s ' ' | tr '\n' ' ')"
        if [ "$vx" = "${XDPTOOLS_TAG#v}" ] && [ "$vb" = "${LIBBPF_TAG#v}" ]; then
            record PASS C-02 "xdp-tools/libbpf" "libxdp ${vx} / libbpf ${vb}（回避策(1)を適用）" "CON-HW-04, CON-SW-07"
        else
            record FAIL C-02 "xdp-tools/libbpf" "ビルドは通ったが pkg-config の版が想定外（libxdp=${vx:-なし}, libbpf=${vb:-なし}）" "CON-HW-04"
        fi
        reclaim "xdp-tools / libbpf のソースとビルド生成物" "${SRC_DIR}/xdp-tools"
    elif [ "$rc" -eq 2 ]; then
        record SKIP C-02 "xdp-tools/libbpf" "$DISK_NOTE" "CON-HW-04"
    else
        cats=$(werror_categories "${BUILD_LOG_DIR}/xdp-tools.log")
        kv "-Werror で止まった警告" "${cats:-なし（-Werror 以外の原因。ログを参照）}"
        record FAIL C-02 "xdp-tools/libbpf" "ビルド失敗（AF_XDP バックエンドが作れない）${cats:+。-Werror で止まった警告: ${cats}}${DISK_NOTE:+。${DISK_NOTE}}" "CON-HW-04, CON-DEV-02"
    fi

    sub "C-03 DPDK＋MTLパッチ"
    run_build "C  DPDK＋MTLパッチ" "$EST_DPDK_PEAK_MB" "$FLOOR_BIG_MB" dpdk build_dpdk
    rc=$?
    if [ "$rc" -eq 0 ]; then
        local dv
        dv=$(pkg-config --modversion libdpdk 2>/dev/null)
        kv "libdpdk" "${dv:-未検出}"
        grep -E 'Library numa found' "${SRC_DIR}/dpdk/build/meson-logs/meson-log.txt" 2>/dev/null | tail -n1 | sed 's/^/  /'
        if ls "${SRC_DIR}/dpdk/build/drivers/"librte_net_af_xdp.so* >/dev/null 2>&1; then
            kv "DPDK af_xdp PMD" "ビルド済み"
        else
            kv "DPDK af_xdp PMD" "未ビルド（MTL は独自の native_af_xdp を使うため参考情報）"
        fi
        # 構成の記録として meson のログだけ残し、ソースとビルドディレクトリは削除する
        # （MTL は ${PREFIX} に導入された DPDK を pkg-config で参照する）
        cp -f "${SRC_DIR}/dpdk/build/meson-logs/meson-log.txt" "${BUILD_LOG_DIR}/dpdk-meson-log.txt" 2>/dev/null
        record PASS C-03 "DPDK" "${DPDK_TAG}＋MTLパッチでビルド成功（libdpdk ${dv:-?}）" "付録B, CON-SW-06"
        reclaim "DPDK のソースとビルドディレクトリ（導入物は ${PREFIX} に残る）" "${SRC_DIR}/dpdk"
    elif [ "$rc" -eq 2 ]; then
        record SKIP C-03 "DPDK" "$DISK_NOTE" "付録B"
    else
        record FAIL C-03 "DPDK" "パッチ適用またはビルドに失敗${DISK_NOTE:+。${DISK_NOTE}}" "付録B, CON-SW-06, CON-HW-01"
    fi

    sub "C-04 MTL"
    local mtl_rc mtl_disk_note
    run_build "C  MTL" "$EST_MTL_PEAK_MB" "$FLOOR_SMALL_MB" mtl build_mtl
    mtl_rc=$?
    mtl_disk_note=$DISK_NOTE
    if [ "$mtl_rc" -eq 2 ]; then
        record SKIP C-04 "MTLビルド" "$mtl_disk_note" "付録B, CON-SW-06"
        record SKIP C-05 "MtlManager" "MTL のビルドを実施していないため未実施" "付録E-1, 付録E-2"
        record SKIP C-06 "MTL開発構成" "MTL のビルドを実施していないため未実施" "付録B"
        record SKIP C-07 "libmtlリンク確認" "MTL のビルドを実施していないため未実施" "付録B"
        return
    fi
    cats=""
    if [ "$mtl_rc" -ne 0 ]; then
        log "  MTL のビルドが失敗したため、-Werror で止まる警告を網羅する診断ビルドを行います（判定には使いません）。"
        run_step mtl-diag mtl_collect_diag
        cats=$(werror_categories "${BUILD_LOG_DIR}/mtl.log" "${BUILD_LOG_DIR}/mtl-diag.log")
        kv "-Werror で止まった警告" "${cats:-なし（-Werror 以外の原因。ログを参照）}"
        kv "失敗したコンパイル単位の数" "$(grep -h -o -E '^FAILED: [^ ]+' "${BUILD_LOG_DIR}/mtl.log" "${BUILD_LOG_DIR}/mtl-diag.log" 2>/dev/null | sort -u | wc -l)"
        grep -h -o -E '^FAILED: [^ ]+' "${BUILD_LOG_DIR}/mtl.log" "${BUILD_LOG_DIR}/mtl-diag.log" 2>/dev/null \
            | sort -u | head -n 20 | sed 's/^/    /'
    fi
    local mv af
    mv=$(pkg-config --modversion mtl 2>/dev/null)
    kv "mtl（pkg-config）" "${mv:-未検出}"
    if grep -q 'libxdp and libbpf not found, no af_xdp backend' "${BUILD_LOG_DIR}/mtl.log" 2>/dev/null; then
        af=no
    elif grep -q -E 'Run-time dependency libxdp found: YES' "${BUILD_LOG_DIR}/mtl.log" 2>/dev/null; then
        af=yes
    else
        af=unknown
    fi
    kv "AF_XDP バックエンド" "$af"
    # 失敗理由に付記する補足（-Werror で止まった警告、容量不足の可能性）
    local why="${cats:+。-Werror で止まった警告: ${cats}}${mtl_disk_note:+。${mtl_disk_note}}"
    if [ "$mtl_rc" -eq 0 ] && [ -n "$mv" ] && [ "$af" = yes ]; then
        record PASS C-04 "MTLビルド" "MTL ${mv}、AF_XDP バックエンド有効（回避策(2)を適用）" "付録B, CON-SW-06, CON-HW-04, CON-SW-07"
    elif [ -n "$mv" ] && [ "$af" = yes ]; then
        record WARN C-04 "MTLビルド" "ライブラリは導入済み（AF_XDP有効）だが付属物（app/manager/RxTxApp 等）のビルドで失敗${why}" "付録B, CON-SW-06"
    elif [ -n "$mv" ]; then
        record FAIL C-04 "MTLビルド" "ライブラリは導入されたが AF_XDP バックエンドが無効（libxdp/libbpf 未検出。C-02 を参照）${why}" "CON-HW-04, CON-DEV-02, 付録B"
    else
        record FAIL C-04 "MTLビルド" "ビルド失敗${why}" "付録B, CON-SW-06, CON-HW-01"
    fi

    # MtlManager: AF_XDP バックエンドが要求する常駐プロセス（付録E-1 multiviewer-mtlmanager.service、付録E-2）
    #   上流 manager/meson.build では実行ファイル名は "MtlManager"。libxdp/libbpf が見つかった場合のみ
    #   XDP プログラム mtl.xdp.o を <prefix>/lib/bpf/ に生成する（見つからないと AF_XDP 非対応版になる）。
    sub "C-05 MtlManager"
    local mgr="${PREFIX}/bin/MtlManager" xdpobj="${PREFIX}/lib/bpf/mtl.xdp.o"
    kv "MtlManager" "$([ -x "$mgr" ] && echo "$mgr" || echo '未生成')"
    kv "XDPプログラム（mtl.xdp.o）" "$([ -f "$xdpobj" ] && echo "$xdpobj" || echo '未生成')"
    if [ -x "$mgr" ] && [ -f "$xdpobj" ]; then
        record PASS C-05 "MtlManager" "MtlManager と XDP プログラム（mtl.xdp.o）が生成された" "付録E-1, 付録E-2, CON-HW-04"
    elif [ -x "$mgr" ]; then
        record FAIL C-05 "MtlManager" "MtlManager は生成されたが mtl.xdp.o が無い（AF_XDP 非対応でビルドされた）" "付録E-1, 付録E-2, CON-HW-04"
    else
        record FAIL C-05 "MtlManager" "MtlManager が生成されていない" "付録E-1, 付録E-2, CON-HW-04"
    fi

    # C-06 / C-07: 自前の受信プロセスから libmtl を使えるか（付録B v4.3、ステップ0 追補3）
    #   C-04 がライブラリを導入できなかった場合（pkg-config mtl が無い）は実施しない。
    sub "C-06 MTL の開発構成（pkg-config・ヘッダ）"
    if [ -z "$mv" ]; then
        record SKIP C-06 "MTL開発構成" "MTL のライブラリが導入されていないため未実施（C-04 を参照）" "付録B"
        record SKIP C-07 "libmtlリンク確認" "MTL のライブラリが導入されていないため未実施（C-04 を参照）" "付録B"
    else
        local mflags mrc minc mlib h hmiss=()
        mflags=$(pkg-config --cflags --libs mtl 2>&1); mrc=$?
        minc=$(pkg-config --variable=includedir mtl 2>/dev/null)
        mlib=$(pkg-config --variable=libdir mtl 2>/dev/null)
        kv "pkg-config --cflags --libs mtl" "$mflags"
        kv "includedir" "${minc:-?}"
        kv "libdir" "${mlib:-?}"
        for h in mtl_api.h st_api.h st20_api.h st30_api.h st_pipeline_api.h st30_pipeline_api.h mtl_build_config.h; do
            [ -f "${minc}/mtl/${h}" ] || hmiss+=("$h")
        done
        if [ "$mrc" -ne 0 ]; then
            record FAIL C-06 "MTL開発構成" "pkg-config --cflags --libs mtl が失敗（${mflags:0:120}）" "付録B, CON-SW-06"
        elif [ ${#hmiss[@]} -gt 0 ]; then
            record FAIL C-06 "MTL開発構成" "ヘッダが ${minc}/mtl に配置されていない: ${hmiss[*]}" "付録B, CON-SW-06"
        elif [ "${mlib#"${PREFIX}"/}" = "$mlib" ]; then
            record FAIL C-06 "MTL開発構成" "pkg-config が本スクリプトでビルドしたもの以外の MTL を参照している（libdir=${mlib}）" "付録B, CON-SW-07"
        else
            record PASS C-06 "MTL開発構成" "pkg-config --cflags --libs mtl が成功し、ヘッダ（st_pipeline_api.h、st20_api.h、st30_pipeline_api.h 等）が配置されている" "付録B, CON-SW-06"
        fi

        sub "C-07 libmtl のリンク確認（最小の C ソースをコンパイル・リンク。実行しない）"
        if [ "$mrc" -ne 0 ]; then
            record SKIP C-07 "libmtlリンク確認" "pkg-config mtl が使えないため未実施（C-06 を参照）" "付録B"
        else
            mkdir -p "$LINKCHECK_DIR"
            write_mtl_linkcheck_src "${LINKCHECK_DIR}/mtl_linkcheck.c"
            if run_step mtl-linkcheck link_check "${LINKCHECK_DIR}/mtl_linkcheck.c" "${LINKCHECK_DIR}/mtl_linkcheck" mtl; then
                show_link_result "${BUILD_LOG_DIR}/mtl-linkcheck.log" 'mtl|rte_|xdp|bpf'
                record PASS C-07 "libmtlリンク確認" "mtl_init、st20p_rx_create（interlaced、2ポート）／get_frame（height・second_field・rtp_timestamp）、st30p_rx_create 等を呼ぶ最小ソースをコンパイル・リンクできた" "付録B, FR-VID-02, FR-AUD-02, FR-CMP-07, FR-CMP-08"
            else
                record FAIL C-07 "libmtlリンク確認" "最小ソースのコンパイルまたはリンクに失敗（${BUILD_LOG_DIR}/mtl-linkcheck.log を参照）" "付録B, CON-SW-06"
            fi
        fi
    fi

    # 成功時のみ MTL のソースとビルドディレクトリを削除する（失敗時は調査のため残す）。
    # 以降のフェーズは ${PREFIX} に導入された MTL だけを使う（FFmpeg はプラグインなしでビルドする）。
    if [ "$mtl_rc" -eq 0 ]; then
        reclaim "MTL のソースとビルドディレクトリ（導入物は ${PREFIX} に残る）" "${SRC_DIR}/mtl"
    fi
}

# =============================================================================
# フェーズD：FFmpeg のビルドと VAAPI の確認
# =============================================================================

build_ffmpeg() {
    clone_pinned "$FFMPEG_REPO" "$FFMPEG_TAG" "$FFMPEG_COMMIT" "${SRC_DIR}/ffmpeg" || return 1
    cd "${SRC_DIR}/ffmpeg" || return 1
    # 共有ライブラリ（libavcodec / libavutil / libavformat 等）と pkg-config 用の .pc を導入する。
    # VAAPI（CON-HW-08）・DRM・Opus（IF-RTC-04）を有効化する。
    # MTL 連携プラグインは使わない（付録B v4.3）ため、パッチの適用も --enable-mtl も行わない。
    local cfg=(--prefix="$PREFIX"
               --enable-shared --disable-static --enable-pic
               --enable-vaapi --enable-libdrm
               --enable-libopus
               --extra-ldflags="${RPATH_FLAGS}")
    echo "configure ${cfg[*]}"
    ./configure "${cfg[@]}" || { tail -n 30 ffbuild/config.log; return 1; }
    make -j"$NPROC" || return 1
    make install || return 1
}

# FFmpeg が無いため GPU を使う項目（ハードウェア判定）を試験できない場合の記録。
#   GPU レンダーノード自体が無いなら、FFmpeg の有無にかかわらず FAIL と判断できる。
record_d_hw_untested() {
    local why=$1
    if [ -z "$RENDER_NODE" ]; then
        record FAIL D-03b "VAAPIデバイス" "GPUレンダーノード（/dev/dri/renderD*）が無い" "CON-HW-08, FR-CMP-01"
        record FAIL D-04 "H.264 Bフレーム無効" "GPUレンダーノードが無いため試験不可" "IF-RTC-03, AC-STR-06, CON-HW-08"
    else
        record SKIP D-03b "VAAPIデバイス" "$why" "CON-HW-08, FR-CMP-01"
        record SKIP D-04 "H.264 Bフレーム無効" "$why" "IF-RTC-03, AC-STR-06, CON-HW-08"
    fi
}

phase_d() {
    phase_header "フェーズD：FFmpeg のビルドと VAAPI の確認" \
        "FFmpeg ${FFMPEG_TAG} をビルドし、次を確認します。" \
        "  ソフトウェア判定: D-01 ビルド / D-03 VAAPI 対応でビルドされたか（GPU は不要）/" \
        "                    D-05 Opus / D-06 開発構成（pkg-config）/" \
        "                    D-07 libavcodec・libavutil・libavformat を呼ぶ最小ソースの" \
        "                         コンパイル・リンク（実行はしない）" \
        "  ハードウェア判定: D-03b VAAPI デバイスが使えるか /" \
        "                    D-04 h264_vaapi で実エンコードし Bフレームが含まれないこと（-bf 0）" \
        "付録B（v4.3）により FFmpeg はライブラリとして使います。MTL 連携プラグインは使わないため、" \
        "プラグインなしでビルドします（MTL の成否とは独立）。" \
        "所要時間の目安: 5〜15分。"
    setup_build_env
    local rc nowhy

    sub "D-01 ビルド（MTL 連携プラグインなし）"
    run_build "D  FFmpeg" "$EST_FFMPEG_PEAK_MB" "$FLOOR_MID_MB" ffmpeg build_ffmpeg
    rc=$?
    if [ "$rc" -eq 0 ] && [ -x "${PREFIX}/bin/ffmpeg" ]; then
        "${PREFIX}/bin/ffmpeg" -hide_banner -version 2>&1 | head -n 3 | sed 's/^/  /'
        record PASS D-01 "FFmpegビルド" "${FFMPEG_TAG}（共有ライブラリ、VAAPI・Opus 有効）でビルド成功" "付録B, CON-SW-06"
        # 以降は ${PREFIX} に導入された ffmpeg・ライブラリ・ヘッダだけを使う
        reclaim "FFmpeg のソースとビルド生成物（導入物は ${PREFIX} に残る）" "${SRC_DIR}/ffmpeg"
    else
        if [ "$rc" -eq 2 ]; then
            record SKIP D-01 "FFmpegビルド" "$DISK_NOTE" "付録B"
            nowhy="FFmpeg のビルドを実施していないため未実施"
        else
            record FAIL D-01 "FFmpegビルド" "configure またはビルドに失敗${DISK_NOTE:+。${DISK_NOTE}}" "付録B, CON-SW-06, CON-HW-01"
            nowhy="FFmpeg のビルド失敗のため未実施"
        fi
        record SKIP D-03 "VAAPI対応ビルド" "$nowhy" "CON-HW-08"
        record_d_hw_untested "$nowhy"
        record SKIP D-05 "Opus" "$nowhy" "IF-RTC-04"
        record SKIP D-06 "FFmpeg開発構成" "$nowhy" "付録B"
        record SKIP D-07 "libavリンク確認" "$nowhy" "付録B"
        return
    fi
    local FF="${PREFIX}/bin/ffmpeg" FP="${PREFIX}/bin/ffprobe"

    sub "D-03 FFmpeg が VAAPI 対応でビルドされているか（GPU は不要）"
    local hw enc flt missing=()
    hw=$("$FF" -hide_banner -hwaccels 2>&1)
    enc=$("$FF" -hide_banner -encoders 2>&1)
    flt=$("$FF" -hide_banner -filters 2>&1)
    printf '%s\n' "$hw" | grep -q -w vaapi || missing+=("hwaccel vaapi")
    printf '%s\n' "$enc" | grep -q -w h264_vaapi || missing+=("h264_vaapi")
    printf '%s\n' "$flt" | grep -q -w scale_vaapi || missing+=("scale_vaapi")
    printf '%s\n' "$flt" | grep -q -w hwupload || missing+=("hwupload")
    kv "overlay_vaapi" "$(printf '%s\n' "$flt" | grep -q -w overlay_vaapi && echo あり || echo なし)"
    kv "deinterlace_vaapi" "$(printf '%s\n' "$flt" | grep -q -w deinterlace_vaapi && echo あり || echo なし)"
    kv "h264_qsv（参考）" "$(printf '%s\n' "$enc" | grep -q -w h264_qsv && echo あり || echo 'なし（本構成では VAAPI を用いる）')"
    if [ ${#missing[@]} -eq 0 ]; then
        if printf '%s\n' "$flt" | grep -q -w overlay_vaapi; then
            record PASS D-03 "VAAPI対応ビルド" "vaapi / h264_vaapi / scale_vaapi / overlay_vaapi / hwupload が組み込まれている" "CON-HW-08, IF-RTC-03, 付録A-4 留意点2"
        else
            record WARN D-03 "VAAPI対応ビルド" "エンコード・スケーリングは組み込まれているが overlay_vaapi が無い（合成方式の設計で考慮）" "CON-HW-08, FR-CMP-01"
        fi
    else
        record FAIL D-03 "VAAPI対応ビルド" "組み込まれていない: ${missing[*]}" "CON-HW-08, FR-CMP-07, IF-RTC-03"
    fi

    sub "D-03b VAAPI デバイスを FFmpeg から使えるか（GPU 上での縮小）"
    if [ -z "$RENDER_NODE" ]; then
        record FAIL D-03b "VAAPIデバイス" "GPUレンダーノード（/dev/dri/renderD*）が無い" "CON-HW-08, FR-CMP-01"
    else
        local vlog="${BUILD_LOG_DIR}/vaapi-device.log"
        # テスト映像（CPU生成）→ GPUへ転送 → GPUで 1920×1080 から 960×540 へ縮小（FR-CMP-01 の1タイル分）
        if "$FF" -hide_banner -nostdin -v error \
               -init_hw_device vaapi=va:"$RENDER_NODE" -filter_hw_device va \
               -f lavfi -i "testsrc2=size=1920x1080:rate=60000/1001" -frames:v 30 \
               -vf "format=nv12,hwupload,scale_vaapi=w=960:h=540,hwdownload,format=nv12" \
               -f null - >"$vlog" 2>&1; then
            record PASS D-03b "VAAPIデバイス" "${RENDER_NODE} を初期化し、GPU 上での縮小（scale_vaapi 1920×1080→960×540）が動作" "CON-HW-08, FR-CMP-01"
        else
            show_excerpt "$vlog"
            record FAIL D-03b "VAAPIデバイス" "${RENDER_NODE} を FFmpeg から使えない（初期化または GPU 上での縮小に失敗）" "CON-HW-08, FR-CMP-01"
        fi
    fi

    sub "D-04 h264_vaapi で実エンコードし Bフレームが無いことを確認（59.94fps・1080p）"
    if [ -z "$RENDER_NODE" ]; then
        record FAIL D-04 "H.264 Bフレーム無効" "GPUレンダーノードが無いため試験不可" "IF-RTC-03, AC-STR-06, CON-HW-08"
    else
        local out="${WORK_TMP}/vaapi-test.h264" elog="${BUILD_LOG_DIR}/vaapi-encode.log" bcount total speed hasb
        local lp lp_used=""
        # テスト映像（CPU生成）→ GPUへ転送 → GPUで縮小・拡大 → GPUでH.264（Bフレームなし、GOP短め）
        # 世代によって通常／低電力（VDEnc）のどちらのエントリポイントがあるかが異なるため両方試す
        for lp in 0 1; do
            rm -f "$out"
            echo "=== low_power=${lp} ===" >>"$elog"
            "$FF" -hide_banner -y -nostdin \
                -init_hw_device vaapi=va:"$RENDER_NODE" -filter_hw_device va \
                -f lavfi -i "testsrc2=size=1920x1080:rate=60000/1001" -frames:v 600 \
                -vf "format=nv12,hwupload,scale_vaapi=w=960:h=540,scale_vaapi=w=1920:h=1080" \
                -c:v h264_vaapi -low_power "$lp" -bf 0 -g 30 -b:v 20M \
                -f h264 "$out" >>"$elog" 2>&1
            if [ -s "$out" ]; then lp_used=$lp; break; fi
        done
        kv "low_power" "${lp_used:-両方失敗}"
        if [ -s "$out" ]; then
            total=$("$FP" -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "$out" 2>/dev/null | wc -l)
            bcount=$("$FP" -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "$out" 2>/dev/null | grep -c '^B')
            hasb=$("$FP" -v error -select_streams v:0 -show_entries stream=has_b_frames -of csv=p=0 "$out" 2>/dev/null)
            speed=$(grep -o 'speed=[ ]*[0-9.]*x' "$elog" | tail -n1 | tr -d ' ')
            kv "総フレーム数" "$total"
            kv "Bフレーム数" "$bcount"
            kv "has_b_frames" "${hasb:-?}"
            kv "処理速度（参考）" "${speed:-?}（1.0x 以上で 59.94fps 実時間に相当。テスト映像生成のCPU負荷を含む）"
            "$FP" -v error -select_streams v:0 -show_entries stream=codec_name,profile,width,height,r_frame_rate -of default=nw=1 "$out" 2>/dev/null | sed 's/^/  /'
            if [ "$bcount" -eq 0 ] && [ "${hasb:-0}" = "0" ] && [ "$total" -gt 0 ]; then
                record PASS D-04 "H.264 Bフレーム無効" "h264_vaapi で${total}フレームをエンコード、Bフレーム0（${speed:-速度不明}）" "IF-RTC-03, AC-STR-06, CON-HW-08"
            else
                record FAIL D-04 "H.264 Bフレーム無効" "Bフレームが含まれる（B=${bcount}, has_b_frames=${hasb:-?}）" "IF-RTC-03, AC-STR-06"
            fi
        else
            show_excerpt "$elog"
            record FAIL D-04 "H.264 Bフレーム無効" "h264_vaapi でのエンコードに失敗（GPUオフロード不可）" "CON-HW-08, FR-CMP-07, IF-RTC-03"
        fi
    fi

    sub "D-05 Opus エンコーダ"
    if printf '%s\n' "$enc" | grep -q -w libopus \
       && "$FF" -hide_banner -nostdin -f lavfi -i "sine=frequency=1000:sample_rate=48000" -ac 2 -t 1 -c:a libopus -f null - >/dev/null 2>&1; then
        record PASS D-05 "Opus" "libopus で48kHz 2chエンコードを確認" "IF-RTC-04"
    else
        record FAIL D-05 "Opus" "libopus エンコーダが無い、またはエンコード失敗" "IF-RTC-04"
    fi

    # D-06 / D-07: 自前の合成プロセスから FFmpeg のライブラリを使えるか（付録B v4.3、ステップ0 追補3）
    local avmods=(libavcodec libavutil libavformat)
    sub "D-06 FFmpeg の開発構成（pkg-config）"
    local avflags avrc avlib vcodec vformat vutil
    avflags=$(pkg-config --cflags --libs "${avmods[@]}" 2>&1); avrc=$?
    avlib=$(pkg-config --variable=libdir libavcodec 2>/dev/null)
    vcodec=$(pkg-config --modversion libavcodec 2>/dev/null)
    vformat=$(pkg-config --modversion libavformat 2>/dev/null)
    vutil=$(pkg-config --modversion libavutil 2>/dev/null)
    kv "pkg-config --cflags --libs ${avmods[*]}" "$avflags"
    kv "libdir" "${avlib:-?}"
    kv "版（期待値）" "libavcodec ${vcodec:-?}（${FFMPEG_LIBAVCODEC_VER}）/ libavformat ${vformat:-?}（${FFMPEG_LIBAVFORMAT_VER}）/ libavutil ${vutil:-?}（${FFMPEG_LIBAVUTIL_VER}）"
    if [ "$avrc" -ne 0 ]; then
        record FAIL D-06 "FFmpeg開発構成" "pkg-config --cflags --libs ${avmods[*]} が失敗（${avflags:0:120}）" "付録B, CON-SW-06"
    elif [ "${avlib#"${PREFIX}"/}" = "$avlib" ] || [ "$vcodec" != "$FFMPEG_LIBAVCODEC_VER" ] \
         || [ "$vformat" != "$FFMPEG_LIBAVFORMAT_VER" ] || [ "$vutil" != "$FFMPEG_LIBAVUTIL_VER" ]; then
        record FAIL D-06 "FFmpeg開発構成" "pkg-config が本スクリプトでビルドした ${FFMPEG_TAG} 以外を参照している（libdir=${avlib:-?}、libavcodec ${vcodec:-?}）" "付録B, CON-SW-07"
    else
        record PASS D-06 "FFmpeg開発構成" "pkg-config --cflags --libs ${avmods[*]} が成功（${FFMPEG_TAG}: libavcodec ${vcodec} / libavformat ${vformat} / libavutil ${vutil}）" "付録B, CON-SW-06"
    fi

    sub "D-07 libav のリンク確認（最小の C ソースをコンパイル・リンク。実行しない）"
    if [ "$avrc" -ne 0 ]; then
        record SKIP D-07 "libavリンク確認" "pkg-config が使えないため未実施（D-06 を参照）" "付録B"
    else
        mkdir -p "$LINKCHECK_DIR"
        write_av_linkcheck_src "${LINKCHECK_DIR}/av_linkcheck.c"
        if run_step av-linkcheck link_check "${LINKCHECK_DIR}/av_linkcheck.c" "${LINKCHECK_DIR}/av_linkcheck" "${avmods[@]}"; then
            show_link_result "${BUILD_LOG_DIR}/av-linkcheck.log" 'libav|libsw|libva|opus'
            record PASS D-07 "libavリンク確認" "avcodec_find_encoder_by_name（h264_vaapi・libopus）、av_hwdevice_ctx_create（VAAPI）、avformat_alloc_output_context2 等を呼ぶ最小ソースをコンパイル・リンクできた" "付録B, IF-RTC-03, IF-RTC-04, CON-HW-08"
        else
            record FAIL D-07 "libavリンク確認" "最小ソースのコンパイルまたはリンクに失敗（${BUILD_LOG_DIR}/av-linkcheck.log を参照）" "付録B, CON-SW-06"
        fi
    fi
}

# =============================================================================
# フェーズE：MediaMTX の入手
# =============================================================================
fetch_mediamtx() {
    local dl="${SRC_DIR}/mediamtx" got
    mkdir -p "$dl" || return 1
    curl -fsSL --retry 3 -o "${dl}/mediamtx.tar.gz" "$MEDIAMTX_URL" || return 1
    got=$(sha256sum "${dl}/mediamtx.tar.gz" | awk '{print $1}')
    echo "sha256 期待=${MEDIAMTX_SHA256} 実際=${got}"
    [ "$got" = "$MEDIAMTX_SHA256" ] || { echo "ERROR: sha256 不一致"; return 1; }
    mkdir -p "${PREFIX}/mediamtx" || return 1
    tar -xzf "${dl}/mediamtx.tar.gz" -C "${PREFIX}/mediamtx" || return 1
}

phase_e() {
    phase_header "フェーズE：MediaMTX の入手" \
        "MediaMTX ${MEDIAMTX_VER} の公式バイナリを取得して sha256 を検証し、" \
        "STUN/TURN を無効化した設定（webrtcICEServers2: []）に、広告するホスト候補として" \
        "127.0.0.1 だけを与えて（webrtcAdditionalHosts）、127.0.0.1 限定で数秒起動し、" \
        "WHEP エンドポイントが応答することを確認します（外部には一切待ち受けません）。"
    sub "E-01 取得と検証"
    local rc
    run_build "E  MediaMTX" "$EST_MTX_PEAK_MB" "$FLOOR_SMALL_MB" mediamtx-fetch fetch_mediamtx
    rc=$?
    if [ "$rc" -ne 0 ] || [ ! -x "${PREFIX}/mediamtx/mediamtx" ]; then
        if [ "$rc" -eq 2 ]; then
            record SKIP E-01 "MediaMTX取得" "$DISK_NOTE" "付録B, NFR-DEP-09"
        else
            record FAIL E-01 "MediaMTX取得" "取得または sha256 検証に失敗${DISK_NOTE:+。${DISK_NOTE}}" "付録B, NFR-DEP-09"
        fi
        record SKIP E-02 "WHEP" "MediaMTX が無いため未実施" "IF-RTC-01"
        record SKIP E-03 "STUN/TURN無効化" "同上" "IF-RTC-07, NFR-SEC-03"
        return
    fi
    reclaim "MediaMTX の取得アーカイブ（展開済みのものは ${PREFIX} に残る）" "${SRC_DIR}/mediamtx"
    local MTX="${PREFIX}/mediamtx/mediamtx" ver
    ver=$("$MTX" --version 2>&1 | head -n1)
    kv "バージョン" "$ver"
    if printf '%s' "$ver" | grep -q "${MEDIAMTX_VER}"; then
        record PASS E-01 "MediaMTX取得" "${MEDIAMTX_VER}（sha256 一致）" "付録B, NFR-DEP-09"
    else
        record FAIL E-01 "MediaMTX取得" "バージョン表示が想定外: ${ver}" "付録B, NFR-DEP-09"
    fi

    sub "E-02 / E-03 WHEP 応答と STUN/TURN 無効化設定"
    local cfg="${WORK_TMP}/mediamtx-verify.yml" mlog="${BUILD_LOG_DIR}/mediamtx-run.log" pid code_opt code_post
    cat >"$cfg" <<'YAML'
# 検証専用設定（127.0.0.1 のみで待ち受ける）
logLevel: info
api: false
metrics: false
pprof: false
playback: false
rtsp: false
rtmp: false
hls: false
srt: false
webrtc: true
webrtcAddress: 127.0.0.1:18889
webrtcLocalUDPAddress: 127.0.0.1:18189
webrtcLocalTCPAddress: ""
# 実機の NIC のアドレスは広告しない（検証は 127.0.0.1 だけで行う）
webrtcIPsFromInterfaces: false
# IF-RTC-07 / 付録F-4: STUN/TURN を無効にする場合、広告するホスト候補を
#   webrtcIPsFromInterfaces か webrtcAdditionalHosts のどちらかで与えないと起動しない
#   （"at least one between 'webrtcIPsFromInterfaces' or 'webrtcAdditionalHosts' must be filled"）。
#   本番では制御用NICのアドレスを与える（SETUP.md の申し送りを参照）。
webrtcAdditionalHosts: ["127.0.0.1"]
# IF-RTC-07 / NFR-SEC-03: STUN/TURN サーバを参照しない
webrtcICEServers2: []
paths:
  verify:
    source: publisher
YAML
    sed 's/^/  cfg: /' "$cfg"
    "$MTX" "$cfg" >"$mlog" 2>&1 &
    pid=$!
    local i
    for i in 1 2 3 4 5 6 7 8 9 10; do
        grep -q 'listener opened on 127.0.0.1:18889' "$mlog" 2>/dev/null && break
        kill -0 "$pid" 2>/dev/null || break
        sleep 1
    done
    code_opt=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 -X OPTIONS http://127.0.0.1:18889/verify/whep 2>/dev/null)
    code_post=$(curl -s -o "${WORK_TMP}/whep-post.txt" -w '%{http_code}' --max-time 5 -X POST \
        -H 'Content-Type: application/sdp' --data-binary $'v=0\r\n' http://127.0.0.1:18889/verify/whep 2>/dev/null)
    local alive=0
    kill -0 "$pid" 2>/dev/null && alive=1
    kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
    sed 's/^/  mediamtx: /' "$mlog" | head -n 30
    kv "WHEP OPTIONS 応答" "${code_opt:-なし}"
    kv "WHEP POST 応答（ストリームなし）" "${code_post:-なし} $(head -c 200 "${WORK_TMP}/whep-post.txt" 2>/dev/null)"
    if [[ "$code_opt" == 2* ]] || [ "$code_post" = "400" ] || [ "$code_post" = "404" ]; then
        record PASS E-02 "WHEP" "WHEP エンドポイントが応答（OPTIONS=${code_opt}, POST=${code_post}）" "IF-RTC-01, FR-STR-01"
    else
        record FAIL E-02 "WHEP" "WHEP エンドポイントが応答しない（OPTIONS=${code_opt:-なし}, POST=${code_post:-なし}）" "IF-RTC-01, FR-STR-01"
    fi
    if [ "$alive" -eq 1 ] && ! grep -q -w 'ERR' "$mlog"; then
        if grep -q -i 'stun' "$mlog"; then
            record WARN E-03 "STUN/TURN無効化" "設定は受理されたが、ログに stun の記述がある（${mlog} を確認）" "IF-RTC-07, NFR-SEC-03"
        else
            record PASS E-03 "STUN/TURN無効化" "webrtcICEServers2: []（STUN/TURN 無効）と webrtcAdditionalHosts（ホスト候補）の設定が受理され、STUN参照なしで起動" "IF-RTC-07, NFR-SEC-03"
        fi
    else
        record FAIL E-03 "STUN/TURN無効化" "STUN/TURN 無効の設定で起動できない（$(grep -m1 -w 'ERR' "$mlog" 2>/dev/null | cut -c1-160)。${mlog} を確認）" "IF-RTC-07, NFR-SEC-03"
    fi
}

# =============================================================================
# フェーズF：linuxptp の導入と確認
# =============================================================================
build_linuxptp() {
    clone_pinned "$LINUXPTP_REPO" "$LINUXPTP_TAG" "$LINUXPTP_COMMIT" "${SRC_DIR}/linuxptp" || return 1
    cd "${SRC_DIR}/linuxptp" || return 1
    make -j"$NPROC" || return 1
    make install prefix="$PREFIX" || return 1
}

phase_f() {
    phase_header "フェーズF：linuxptp の導入と確認" \
        "linuxptp ${LINUXPTP_TAG} をソースからビルドし、ptp4l / phc2sys / pmc が使えること、" \
        "clientOnly 設定（FR-PTP-05：Client専用の固定に必須）を解釈できることを確認します。" \
        "ptp4l は存在しないインターフェース名を指定して設定の解釈だけを確かめるため、" \
        "PTP パケットは一切送出しません。"
    sub "F-01 ビルド"
    local SB="${PREFIX}/sbin" rc
    run_build "F  linuxptp" "$EST_PTP_PEAK_MB" "$FLOOR_SMALL_MB" linuxptp build_linuxptp
    rc=$?
    if [ "$rc" -eq 0 ] && [ -x "${SB}/ptp4l" ] && [ -x "${SB}/phc2sys" ] && [ -x "${SB}/pmc" ]; then
        kv "ptp4l -v" "$("${SB}/ptp4l" -v 2>&1 | head -n1)"
        record PASS F-01 "linuxptpビルド" "${LINUXPTP_TAG}: ptp4l / phc2sys / pmc を導入" "CON-SW-01, CON-SW-02"
        reclaim "linuxptp のソースとビルド生成物（導入物は ${PREFIX} に残る）" "${SRC_DIR}/linuxptp"
    else
        if [ "$rc" -eq 2 ]; then
            record SKIP F-01 "linuxptpビルド" "$DISK_NOTE" "CON-SW-01"
        else
            record FAIL F-01 "linuxptpビルド" "ビルド失敗、または ptp4l/phc2sys/pmc が揃わない${DISK_NOTE:+。${DISK_NOTE}}" "CON-SW-01"
        fi
        record SKIP F-02 "clientOnly" "linuxptp が無いため未実施" "FR-PTP-05, IF-PTP-05"
        return
    fi

    sub "F-02 clientOnly 設定の解釈"
    local good="${WORK_TMP}/ptp4l-clientonly.conf" bad="${WORK_TMP}/ptp4l-bogus.conf" og ob
    printf '[global]\nclientOnly 1\ndomainNumber 127\n' >"$good"
    printf '[global]\nmvVerifyNoSuchOption 1\n' >"$bad"
    og=$(timeout 5 "${SB}/ptp4l" -f "$good" -i mvverify-none0 -S -m -q 2>&1)
    ob=$(timeout 5 "${SB}/ptp4l" -f "$bad"  -i mvverify-none0 -S -m -q 2>&1)
    log "  clientOnly 設定での出力:"; printf '%s\n' "$og" | head -n 5 | sed 's/^/    /'
    log "  対照（存在しない設定項目）での出力:"; printf '%s\n' "$ob" | head -n 5 | sed 's/^/    /'
    if printf '%s\n' "$ob" | grep -q -E 'unknown option|failed to parse' \
       && ! printf '%s\n' "$og" | grep -q -E 'unknown option|failed to parse'; then
        record PASS F-02 "clientOnly" "clientOnly 1 が設定として受理される（対照の不正項目は拒否される）" "FR-PTP-05, IF-PTP-05, 付録A-3"
    else
        record FAIL F-02 "clientOnly" "clientOnly を設定として解釈できない" "FR-PTP-05, IF-PTP-05, 付録A-3"
    fi
}

# =============================================================================
# 実行
# =============================================================================
if [ "$INFO_ONLY" -eq 0 ]; then
    phase_b
    # ethtool / vainfo が無かった場合は導入後に再確認する
    if [ "$NEED_RECHECK_NIC" -eq 1 ] || [ "$NEED_RECHECK_GPU" -eq 1 ]; then
        phase_header "フェーズA（再確認）：依存導入後の NIC / GPU 詳細" \
            "フェーズA の時点で ethtool / vainfo が無かった項目を確認します（読み取りのみ）。"
        [ "$NEED_RECHECK_NIC" -eq 1 ] && phase_a_nic
        [ "$NEED_RECHECK_GPU" -eq 1 ] && phase_a_gpu
        [ "$NEED_RECHECK_NIC" -eq 1 ] && record SKIP A-06 "NIC詳細" "ethtool を導入できず確認できない（フェーズB を参照）" "CON-HW-02〜05"
        [ "$NEED_RECHECK_GPU" -eq 1 ] && record SKIP A-11 "VAAPI" "vainfo を導入できず確認できない（フェーズB を参照）" "CON-HW-08"
    fi

    # ビルド系フェーズは毎回作り直す（再実行可能性と、古い成果物による誤判定の防止）
    safe_rm_verify_dir "$SRC_DIR"
    safe_rm_verify_dir "$PREFIX"
    mkdir -p "$SRC_DIR" "$PREFIX"

    phase_c
    phase_d
    phase_e
    phase_f
fi

# =============================================================================
# 結果一覧
# =============================================================================
ELAPSED=$(( $(date +%s) - START_EPOCH ))
printf '\n'
printf '=============================================================================\n'
printf ' 結果一覧（所要 %d分%02d秒）\n' $((ELAPSED / 60)) $((ELAPSED % 60))
printf '=============================================================================\n'
# TSV の category 列: SW=ソフトウェア判定 / HW=ハードウェア判定
printf 'category\tstatus\tid\titem\treason\trequirements\n' >"$SUMMARY_FILE"
n_fail_total=0
SW_PASS=0; SW_FAIL=0; SW_WARN=0; SW_SKIP=0
HW_PASS=0; HW_FAIL=0; HW_WARN=0; HW_SKIP=0
for cat in SW HW; do
    printf '\n'
    if [ "$cat" = SW ]; then
        printf ' ■ ソフトウェア判定の項目 … このOSで確定スタック（付録B）がビルド・リンクできるか\n'
    else
        printf ' ■ ハードウェア判定の項目 … この機械が要件（CON-HW-* 等）を満たすか\n'
    fi
    printf -- '-----------------------------------------------------------------------------\n'
    np=0; nf=0; nw=0; ns=0
    for i in "${!RES_STATUS[@]}"; do
        [ "${RES_CAT[$i]}" = "$cat" ] || continue
        s=${RES_STATUS[$i]}
        case "$s" in PASS) np=$((np+1));; FAIL) nf=$((nf+1));; WARN) nw=$((nw+1));; SKIP) ns=$((ns+1));; esac
        printf ' [%-4s] %-5s %s\n' "$s" "${RES_ID[$i]}" "${RES_ITEM[$i]}"
        printf '               理由: %s\n' "${RES_REASON[$i]}"
        printf '               要件: %s\n' "${RES_REQ[$i]}"
        printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$cat" "$s" "${RES_ID[$i]}" "${RES_ITEM[$i]}" "${RES_REASON[$i]}" "${RES_REQ[$i]}" >>"$SUMMARY_FILE"
    done
    printf ' 小計: PASS=%d  FAIL=%d  WARN=%d  SKIP=%d\n' "$np" "$nf" "$nw" "$ns"
    n_fail_total=$((n_fail_total + nf))
    if [ "$cat" = SW ]; then SW_PASS=$np; SW_FAIL=$nf; SW_WARN=$nw; SW_SKIP=$ns
    else HW_PASS=$np; HW_FAIL=$nf; HW_WARN=$nw; HW_SKIP=$ns; fi
done

# ディスク使用量（実測）。A-05 の見積もりの見直しと、VM の容量拡張の判断に使う
printf '\n'
printf -- '-----------------------------------------------------------------------------\n'
printf ' ディスク使用量（各ビルドでの増加の実測。A-05 の見積もりの見直しに使う）\n'
printf -- '-----------------------------------------------------------------------------\n'
if [ ${#DISK_ROWS[@]} -eq 0 ]; then
    printf '  （ビルド系フェーズを実施していないため、記録なし）\n'
else
    for row in "${DISK_ROWS[@]}"; do
        IFS='|' read -r d_label d_est d_meas d_av <<<"$row"
        if [ "$d_meas" = "-" ]; then d_meas_s="未実施"; else d_meas_s="$(fmt_gib "$d_meas") GiB"; fi
        printf '  %s: 見積もり %s GiB ／ 実測 %s ／ 終了時の空き %s GiB\n' \
            "$d_label" "$(fmt_gib "$d_est")" "$d_meas_s" "$(fmt_gib "$d_av")"
    done
    printf '  （/opt/multiviewer-verify の現在の使用量: %s GiB）\n' "$(fmt_gib "$(du -sm "$VERIFY_ROOT" 2>/dev/null | awk '{print $1+0}')")"
fi
if [ ${#DISK_SHORT[@]} -gt 0 ]; then
    printf '  容量不足:\n'
    for row in "${DISK_SHORT[@]}"; do printf '    - %s\n' "$row"; done
fi

# 系統ごとの判定（FAIL があれば FAIL、無くても SKIP があれば未確定）
judge() {  # <FAIL数> <SKIP数> <WARN数> <未実施なら1>
    if [ "${4:-0}" -eq 1 ]; then echo "未実施（--info-only）"
    elif [ "$1" -gt 0 ] && [ "$2" -gt 0 ]; then echo "FAIL（FAIL ${1}件、SKIP ${2}件）"
    elif [ "$1" -gt 0 ]; then echo "FAIL（FAIL ${1}件）"
    elif [ "$2" -gt 0 ]; then echo "未確定（SKIP ${2}件）"
    elif [ "$3" -gt 0 ]; then echo "PASS（WARN ${3}件。内容を確認してください）"
    else echo "PASS"
    fi
}
SW_J=$(judge "$SW_FAIL" "$SW_SKIP" "$SW_WARN" "$INFO_ONLY")
HW_J=$(judge "$HW_FAIL" "$HW_SKIP" "$HW_WARN" 0)

printf '\n'
printf '=============================================================================\n'
printf ' 最終判定\n'
printf -- '-----------------------------------------------------------------------------\n'
printf ' ソフトウェア判定: %s\n' "$SW_J"
printf '   … このOSで確定スタック（付録B）がビルドでき、自前のプロセスからリンクできるか\n'
printf ' ハードウェア判定: %s\n' "$HW_J"
printf '   … この機械が要件（CON-HW-* 等）を満たすか\n'
printf -- '-----------------------------------------------------------------------------\n'
printf ' ステップ1に進む条件（2段階）\n'
printf '   ソフトウェア判定が PASS（検証用 VM で可） → ステップ1の実装に着手してよい\n'
printf '   対象機でハードウェア判定が PASS           → ステップ1の実機での検証に進んでよい\n'
printf -- '-----------------------------------------------------------------------------\n'
if [ "$INFO_ONLY" -eq 1 ]; then
    printf ' → 情報収集のみ（--info-only）のため、ソフトウェア判定は行っていません。\n'
    printf '   ハードウェア判定は、移設先の事前確認の参考にしてください。\n'
elif [ "$SW_FAIL" -gt 0 ]; then
    printf ' → ソフトウェアに問題があります。このOSで確定スタックがビルド・リンクできない項目があります。\n'
    printf '   ステップ1の実装にはまだ着手できません。\n'
    printf '   FAIL の項目（要件ID）と、ログ一式を報告してください。\n'
    printf '   別の方式（別のライブラリ・版・コンパイラ等）で代替してはいけません（CON-SW-06）。\n'
elif [ "$SW_SKIP" -gt 0 ]; then
    printf ' → ソフトウェア判定が確定していません（SKIP %d件）。ステップ1の実装にはまだ着手できません。\n' "$SW_SKIP"
    printf '   SKIP の理由（前段の失敗、ディスク容量不足等）を解消して再実行してください。\n'
elif [ "$HW_FAIL" -gt 0 ] || [ "$HW_SKIP" -gt 0 ]; then
    printf ' → ソフトウェア判定は PASS です。ステップ1の実装に着手できます。\n'
    printf '   この機械はハードウェア要件を満たしていない（または確認できない）ため、\n'
    printf '   ステップ1の実機での検証は、対象機（デプロイ先の実機）で本スクリプトを実行し、\n'
    printf '   ハードウェア判定が PASS になってから行ってください。\n'
    printf '   （検証用 VM ではハードウェア判定の FAIL は想定内です）\n'
else
    printf ' → ソフトウェア・ハードウェアとも PASS です。\n'
    printf '   ステップ1の実装に着手でき、この機械が対象機であれば実機での検証にも進めます。\n'
fi
if [ $((SW_WARN + HW_WARN)) -gt 0 ]; then
    printf '   WARN が %d 件あります。内容を確認して報告してください。\n' $((SW_WARN + HW_WARN))
fi
if [ "$SW_FAIL" -gt 0 ] && [ "$INFO_ONLY" -eq 0 ]; then
    printf '   ビルド失敗の場合は %s/ 配下の該当ログも添付してください。\n' "$BUILD_LOG_DIR"
fi
printf -- '-----------------------------------------------------------------------------\n'
printf ' ログファイル : %s\n' "$LOG_FILE"
printf ' 結果一覧TSV  : %s\n' "$SUMMARY_FILE"
printf ' ビルドログ   : %s/\n' "$BUILD_LOG_DIR"
printf ' 本スクリプトはネットワーク設定の変更・再起動・サービス停止を行っていません。\n'
printf '=============================================================================\n'

# tee への出力を確実に書き切ってから終了する
exec >&- 2>&-
wait "$TEE_PID" 2>/dev/null || sleep 1
# 終了コード: FAIL が 1 件でもあれば 1（ソフトウェア・ハードウェアのどちらでも）
[ "$n_fail_total" -gt 0 ] && exit 1
exit 0
