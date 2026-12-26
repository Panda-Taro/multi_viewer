#!/usr/bin/env bash
# =============================================================================
# run-mtl-interlace-loopback.sh
#
# MultiViewer ステップ0 追補4 ― MTL のインターレース受信のループバック実測（検証専用）
#
# 実行方法（リポジトリの最上位で）:
#   sudo bash setup/mtl-loopback/run-mtl-interlace-loopback.sh
#
# 前提: setup/verify-environment.sh で MTL を /opt/multiviewer-verify/prefix に導入済みであること
#       （ソフトウェア判定 PASS 済みの環境）。
#
# このスクリプトがやること:
#   1) 前提の確認（root、導入済みの MTL、lo の状態。すべて読み取りのみ）
#   2) 試験プログラム（mtl-interlace-loopback.c）を /opt/multiviewer-verify/loopback/ にビルド
#   3) 安全確認（--preflight）: Hyper-V 上で DPDK の vdev_netvsc が SSH の NIC に触れないことを、
#      読み取りのみで確かめる。確かめられなければ、ここで中止する
#   4) hugepages（2MiB）の一時確保: /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages に書く。
#      永続設定（/etc/sysctl.conf、/etc/sysctl.d、GRUB 等）には書かない。
#      終了時（正常・異常・Ctrl+C のいずれでも）に元の値へ戻す。足りていれば何も変えない
#   5) 試験の実行（nice -n 10、timeout 付き）と、結果の保存
#      /opt/multiviewer-verify/logs/loopback-<日時>/ に report.txt・fields.csv・mtl.log 等を置く
#
# このスクリプトがやらないこと:
#   - ネットワーク設定の変更（ip・tc・netplan・ethtool・sysctl net.* を使わない）
#   - 再起動、既存サービスの停止・無効化、パッケージの導入・削除
#   - 永続設定の書き込み、/opt/multiviewer/ の作成、本体のソースツリーへの書き込み
#
# 環境変数（省略可）:
#   HUGEPAGES_2M   必要な 2MiB ページの空き（既定 1024 = 2GiB。減らして続行しない）
#   HP_PROFILE     hugepages の条件。real（既定。実機＝NFR-DEP-12）か vm（検証用 VM。明示したときだけ）
#                  条件の値と判定は hugepages.sh にまとめている。満たさなければ何も変更せず中止する
#   WARMUP_S       立ち上がりとして捨てる秒数（既定 3）
#   CAPTURE_S      記録する秒数（既定 10）
#   SHOW           並びを表示するフィールド数（既定 40）
#   LCORES         MTL に渡す lcore の一覧（既定は指定なし＝MTL／DPDK の既定）
#   PREFLIGHT_ONLY 1 にすると、ビルドと安全確認（3）までで終了する（hugepages も MTL も触らない）
#
# 終了コード: 0=5項目すべて PASS / 1=FAIL あり / 2=確認不可あり / 3=準備失敗・安全確認で中止 /
#             124=時間切れ
# =============================================================================
set -u
set -o pipefail

VERIFY_ROOT="/opt/multiviewer-verify"
PREFIX="${VERIFY_ROOT}/prefix"
WORK_DIR="${VERIFY_ROOT}/loopback"
TS="$(date +%Y%m%d-%H%M%S)"
OUT="${VERIFY_ROOT}/logs/loopback-${TS}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="${SCRIPT_DIR}/mtl-interlace-loopback.c"
BIN="${WORK_DIR}/mtl-interlace-loopback"

# hugepages の判定・一時確保・復元（HUGEPAGES_2M・HP_PROFILE・HP_DIR・HP_NR もここで決まる）
# shellcheck source=hugepages.sh
. "${SCRIPT_DIR}/hugepages.sh" || exit 3
WARMUP_S="${WARMUP_S:-3}"
CAPTURE_S="${CAPTURE_S:-10}"
SHOW="${SHOW:-40}"
LCORES="${LCORES:-}"
PREFLIGHT_ONLY="${PREFLIGHT_ONLY:-0}"

say() { printf '%s\n' "$*"; }
hr() { say "-----------------------------------------------------------------------------"; }
die() {
    say ""
    say "中止: $*"
    exit 3
}

# 終了時（正常・異常・中断のいずれでも）に hugepages を元の値へ戻す
trap hp_restore EXIT
trap 'say ""; say "中断されました。"; exit 130' INT TERM

meminfo_kb() { awk -v k="$1:" '$1 == k { print $2 }' /proc/meminfo; }

say "============================================================================="
say " MTL インターレース受信のループバック実測（ステップ0 追補4、検証専用）"
say "============================================================================="

# -----------------------------------------------------------------------------
# 1) 前提の確認（読み取りのみ）
# -----------------------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "root で実行してください（sudo bash $0）。hugepages の一時確保と、MTL の kernel socket（SO_BINDTODEVICE 等）に root 権限が要ります。"
[ -f "$SRC" ] || die "試験プログラムのソースが見つかりません: ${SRC}"
[ -d "$PREFIX" ] || die "${PREFIX} がありません。先に setup/verify-environment.sh を実行してください。"
command -v gcc >/dev/null 2>&1 || die "gcc が見つかりません（verify-environment.sh の導入物を確認してください）。"
command -v pkg-config >/dev/null 2>&1 || die "pkg-config が見つかりません。"
[ -f "$HP_NR" ] || die "${HP_NR} がありません（2MiB の hugepages を使えないカーネル構成）。"

# hugepages の条件（NFR-DEP-12）を、ビルドやファイルの作成より先に確かめる。満たさなければ何も変更せず
# 中止する。確保の直前にも、もう一度確かめる（PREFLIGHT_ONLY では確保しないので、最後に結果だけを出す）
if [ "$PREFLIGHT_ONLY" != "1" ]; then hp_require || exit 3; fi

ARCH=$(gcc -dumpmachine 2>/dev/null || echo x86_64-linux-gnu)
export PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig:${PREFIX}/lib/${ARCH}/pkgconfig:${PREFIX}/lib64/pkgconfig:${PREFIX}/share/pkgconfig"
export LD_LIBRARY_PATH="${PREFIX}/lib:${PREFIX}/lib/${ARCH}:${PREFIX}/lib64"
RPATH_FLAGS="-Wl,-rpath,${PREFIX}/lib -Wl,-rpath,${PREFIX}/lib/${ARCH} -Wl,-rpath,${PREFIX}/lib64"

MTL_VER=$(pkg-config --modversion mtl 2>/dev/null) || die "pkg-config mtl が使えません（${PREFIX} に MTL が導入されていない）。"
MTL_LIBDIR=$(pkg-config --variable=libdir mtl 2>/dev/null)
case "$MTL_LIBDIR" in
    "${PREFIX}"/*) ;;
    *) die "pkg-config が ${PREFIX} 以外の MTL を参照しています（libdir=${MTL_LIBDIR}）。" ;;
esac

mkdir -p "$OUT" "$WORK_DIR" || die "${OUT} または ${WORK_DIR} を作れません。"

# lo の状態（読み取りのみ。/sys と /proc から読む）
LO_FLAGS=$(cat /sys/class/net/lo/flags 2>/dev/null || echo 0)
LO_UP=$(( LO_FLAGS & 1 ))
LO_HAS_127=0
grep -q '127\.0\.0\.1' /proc/net/fib_trie 2>/dev/null && LO_HAS_127=1

{
    say "日時                : $(date '+%Y-%m-%d %H:%M:%S %z')"
    say "ホスト              : $(uname -n)  カーネル $(uname -r)"
    say "OS                  : $(. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-?}")"
    say "CPU 数              : $(nproc 2>/dev/null)"
    say "メモリ              : MemTotal $(( $(meminfo_kb MemTotal) / 1024 )) MiB / MemAvailable $(( $(meminfo_kb MemAvailable) / 1024 )) MiB"
    say "gcc                 : $(gcc --version 2>/dev/null | head -n1)"
    say "MTL（pkg-config）   : ${MTL_VER}（libdir ${MTL_LIBDIR}）"
    say "ハイパーバイザ      : $(systemd-detect-virt 2>/dev/null || echo 不明)"
    say "lo                  : flags=${LO_FLAGS}（UP=${LO_UP}）、127.0.0.1 $( [ "$LO_HAS_127" -eq 1 ] && echo あり || echo 見つからない )"
    say "hugepages（2MiB）   : nr=$(cat "$HP_NR") free=$(cat "${HP_DIR}/free_hugepages")（実行前）"
    if command -v git >/dev/null 2>&1 && git -C "$SCRIPT_DIR" rev-parse --short HEAD >/dev/null 2>&1; then
        say "リポジトリ          : $(git -C "$SCRIPT_DIR" rev-parse --short HEAD)"
    fi
    say "設定                : HUGEPAGES_2M=${HUGEPAGES_2M} HP_PROFILE=${HP_PROFILE} WARMUP_S=${WARMUP_S} CAPTURE_S=${CAPTURE_S} SHOW=${SHOW} LCORES=${LCORES:-（指定なし）}"
} | tee "${OUT}/env.txt"

[ "$LO_UP" -eq 1 ] || die "lo が UP になっていません。本スクリプトはネットワーク設定を変更しないため、ここで止めます。"
[ "$LO_HAS_127" -eq 1 ] || say "注意: /proc/net/fib_trie に 127.0.0.1 が見つかりません。MTL の初期化で失敗する可能性があります。"

# -----------------------------------------------------------------------------
# 2) ビルド
# -----------------------------------------------------------------------------
hr
say "ビルド: ${BIN}"
MTL_FLAGS=$(pkg-config --cflags --libs mtl)
{
    echo "+ gcc -O2 -g -Wall -Wextra -o ${BIN} ${SRC} ${MTL_FLAGS} -lpthread ${RPATH_FLAGS}"
    # shellcheck disable=SC2086  # pkg-config の出力と RPATH_FLAGS は空白で区切って渡す
    gcc -O2 -g -Wall -Wextra -o "$BIN" "$SRC" $MTL_FLAGS -lpthread $RPATH_FLAGS
} >"${OUT}/build.log" 2>&1
BUILD_RC=$?
say "  コンパイラ警告: $(grep -c ': warning:' "${OUT}/build.log") 件（${OUT}/build.log）"
if [ "$BUILD_RC" -ne 0 ]; then
    tail -n 30 "${OUT}/build.log"
    die "ビルドに失敗しました（${OUT}/build.log）。"
fi

# -----------------------------------------------------------------------------
# 3) 安全確認（読み取りのみ。MTL は初期化しない）
# -----------------------------------------------------------------------------
hr
"$BIN" --preflight --report "${OUT}/preflight.txt"
PF_RC=$?
[ "$PF_RC" -eq 0 ] || die "安全確認で中止しました（${OUT}/preflight.txt）。hugepages もネットワーク設定も変更していません。"
if [ "$PREFLIGHT_ONLY" = "1" ]; then
    hr
    say "（参考）本番の実行で hugepages を確保するときの判定（PREFLIGHT_ONLY では確保しない）:"
    hp_check
    hr
    say "PREFLIGHT_ONLY=1 のため、ここで終了します（hugepages も MTL も触っていません）。"
    say "保存先: ${OUT}"
    exit 0
fi

# -----------------------------------------------------------------------------
# 4) hugepages の一時確保（判定してから。満たさなければ確保せずに中止。足りていれば何もしない）
# -----------------------------------------------------------------------------
hr
hp_reserve "${OUT}/hugepages-orig.txt" || exit 3

# -----------------------------------------------------------------------------
# 5) 試験の実行
# -----------------------------------------------------------------------------
hr
LIMIT_S=$(awk -v w="$WARMUP_S" -v c="$CAPTURE_S" 'BEGIN { printf "%d", w + c + 90 }')
say "試験を実行します（立ち上がり ${WARMUP_S} 秒 + 記録 ${CAPTURE_S} 秒。初期化を含め 1 分ほど。上限 ${LIMIT_S} 秒）。"
say "  MTL のログは ${OUT}/mtl.log に保存します。"
args=(--warmup "$WARMUP_S" --seconds "$CAPTURE_S" --show "$SHOW"
      --report "${OUT}/report.txt" --csv "${OUT}/fields.csv")
[ -n "$LCORES" ] && args+=(--lcores "$LCORES")
(
    cd "$OUT" || exit 3
    exec timeout -k 10 "$LIMIT_S" nice -n 10 "$BIN" "${args[@]}"
) >"${OUT}/mtl.log" 2>&1
RC=$?

say "  終了コード: ${RC}"
say "  hugepages（2MiB）: nr=$(cat "$HP_NR") free=$(cat "${HP_DIR}/free_hugepages")（実行直後）"
if [ -s "${OUT}/report.txt" ] && [ "$RC" -le 2 ]; then
    cat "${OUT}/report.txt"
else
    if [ "$RC" -eq 124 ] || [ "$RC" -eq 137 ]; then
        say "時間切れで停止しました。"
        RC=124
    fi
    say "MTL のログ（末尾 40 行）:"
    tail -n 40 "${OUT}/mtl.log"
fi

hp_restore
hr
say "保存先: ${OUT}"
say "  env.txt        実行環境"
say "  build.log      ビルドのログ"
say "  preflight.txt  安全確認の結果"
say "  report.txt     判定と集計（上に表示したもの）"
say "  fields.csv     受信したフィールドごとの記録（second_field・rtp_timestamp 等）"
say "  mtl.log        MTL のログ（試験プログラムの出力を含む）"
exit "$RC"
