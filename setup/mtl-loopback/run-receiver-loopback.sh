#!/usr/bin/env bash
# =============================================================================
# run-receiver-loopback.sh
#
# MultiViewer ステップ1a ― 受信部（receiver/ の mv-receiver）の検証（VM のループバック、検証専用）
#
# ステップ1b で受信部は映像 4 系統になった。本スクリプトは系統1 だけを使う 1a の確認項目を
# そのまま確かめる（summary のキーは video1.*）。4 系統と共有メモリの確認は
# run-receiver-1b-loopback.sh で行う。
#
# 実行方法（リポジトリの最上位で）:
#   sudo bash setup/mtl-loopback/run-receiver-loopback.sh
#
# 前提: setup/verify-environment.sh で MTL を /opt/multiviewer-verify/prefix に導入済みであること。
#       ステップ0 追補4 の試験台（run-mtl-interlace-loopback.sh）と同じ仕組みで動く。
#
# このスクリプトがやること:
#   1) 前提の確認（root、導入済みの MTL、lo の状態。すべて読み取りのみ）
#   2) ビルド: 受信部（mv-receiver、mv-sdp-check、test_sdp）と送信プログラム（mtl-st2110-tx）を
#      /opt/multiviewer-verify/receiver-loopback/ に作る（リポジトリには書かない）
#   3) 確認1・確認6（MTL 不要）: SDP の単体試験、付録F の 4 本の解釈結果、拒否の理由
#   4) 安全確認（--preflight）: Hyper-V の vdev_netvsc が SSH の NIC に触れないことを読み取りのみで
#      確かめる（付録F-4）。確かめられなければ、ここで中止する
#   5) hugepages（2MiB）の一時確保（永続設定には書かない。終了時に元の値へ戻す）
#   6) 受信の試験（R1〜R4）: 受信部を先に起動 → 送信プログラムを RUN_S 秒動かして止める →
#      SETTLE_S 秒待って受信部を止める。受信部の集計（summary.txt）で判定する
#        R1  映像 BPM・ドメイン55（a=recvonly 付き）＋ 音声 ptime 0.12・ドメイン127
#        R2  映像 GPM・ドメイン127（GM 全ゼロ）    ＋ 音声 ptime 0.125・ドメイン55
#        R3  映像 BPM・ドメイン55                  ＋ 音声 ptime 1
#        R4  音声のみ。送信は ptime 0.125、受信側の SDP は ptime 1 と記載（IF-AUD-04 の作り直し）
#   7) 判定のまとめ（report.txt）
#
# このスクリプトがやらないこと:
#   - ネットワーク設定の変更（ip・tc・netplan・ethtool・sysctl net.* を使わない）
#   - 再起動、既存サービスの停止・無効化、パッケージの導入・削除
#   - 永続設定の書き込み、/opt/multiviewer/ の作成、リポジトリへの書き込み
#   受信部は試験中だけ /dev/shm に mv-verify-video1〜4・mv-verify-audio を作り、終了時に消す。
#
# VM では確認5（A系停止時の 2 ポート受信の継続）は実施できない。MTL はセッションの 2 ポートを
# ポート名で対応付けるため（lib/src/mt_util.c mt_build_port_map）、同じ kernel:lo を P と R に
# 指定するとセッションの作成に失敗する。lo 以外の安全なインターフェースも無い（SSH の NIC 1 つ）。
# 確認5 と許容経路差の計測は実機（2 ポート）で行う（SETUP.md）。
#
# 環境変数（省略可）:
#   HUGEPAGES_2M   確保する 2MiB ページ数の目標（既定 1024 = 2GiB。足りなければ 512 まで下げる）
#   MEM_RESERVE_MB hugepages に回さず OS 用に残すメモリ（既定 768）
#   RUN_S          各試験で送信する秒数（既定 20）
#   SETTLE_S       送信を止めてから受信部を止めるまでの秒数（既定 4。信号なしの判定は約 1 秒）
#   SCENARIOS      実行する試験（既定 "R1 R2 R3 R4"）
#   PREFLIGHT_ONLY 1 にすると、ビルド・確認1・確認6・安全確認までで終了する（hugepages も MTL も触らない）
#
# 終了コード: 0=すべて PASS（VM で実施不可の確認5 を除く）/ 1=FAIL あり / 3=準備失敗・安全確認で中止
# =============================================================================
set -u
set -o pipefail

VERIFY_ROOT="/opt/multiviewer-verify"
PREFIX="${VERIFY_ROOT}/prefix"
WORK_DIR="${VERIFY_ROOT}/receiver-loopback"
TS="$(date +%Y%m%d-%H%M%S)"
OUT="${VERIFY_ROOT}/logs/receiver-loopback-${TS}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
RX_DIR="${REPO_DIR}/receiver"
SAMPLES="${RX_DIR}/tests/samples"
TX_SRC="${SCRIPT_DIR}/mtl-st2110-tx.c"
RX_BIN="${WORK_DIR}/mv-receiver"
CHK_BIN="${WORK_DIR}/mv-sdp-check"
TEST_BIN="${WORK_DIR}/test_sdp"
TX_BIN="${WORK_DIR}/mtl-st2110-tx"

HUGEPAGES_2M="${HUGEPAGES_2M:-1024}"
HUGEPAGES_MIN=512
MEM_RESERVE_MB="${MEM_RESERVE_MB:-768}"
RUN_S="${RUN_S:-20}"
SETTLE_S="${SETTLE_S:-4}"
SCENARIOS="${SCENARIOS:-R1 R2 R3 R4}"
PREFLIGHT_ONLY="${PREFLIGHT_ONLY:-0}"

HP_DIR="/sys/kernel/mm/hugepages/hugepages-2048kB"
HP_NR="${HP_DIR}/nr_hugepages"
HP_ORIG=""
HP_CHANGED=0
RX_PID=""

say() { printf '%s\n' "$*"; }
hr() { say "-----------------------------------------------------------------------------"; }
die() {
    say ""
    say "中止: $*"
    exit 3
}

# 受信部が残っていれば止め、hugepages を元の値へ戻す（EXIT で必ず呼ばれる）
cleanup() {
    if [ -n "$RX_PID" ] && kill -0 "$RX_PID" 2>/dev/null; then
        kill -TERM "$RX_PID" 2>/dev/null
        sleep 2
        kill -KILL "$RX_PID" 2>/dev/null
    fi
    RX_PID=""
    # 受信部が強制終了した場合に備え、検証用の共有メモリを消す（この名前だけ）
    rm -f /dev/shm/mv-verify-video1 /dev/shm/mv-verify-video2 /dev/shm/mv-verify-video3 \
        /dev/shm/mv-verify-video4 /dev/shm/mv-verify-audio
    if [ "$HP_CHANGED" -eq 1 ] && [ -n "$HP_ORIG" ]; then
        if echo "$HP_ORIG" >"$HP_NR" 2>/dev/null; then
            say "hugepages（2MiB）を元の値 ${HP_ORIG} に戻しました（現在 $(cat "$HP_NR" 2>/dev/null)）。"
        else
            say "警告: hugepages を元の値に戻せませんでした。次のコマンドで戻してください:"
            say "  echo ${HP_ORIG} | sudo tee ${HP_NR}"
        fi
        HP_CHANGED=0
    fi
}
trap cleanup EXIT
trap 'say ""; say "中断されました。"; exit 130' INT TERM

meminfo_kb() { awk -v k="$1:" '$1 == k { print $2 }' /proc/meminfo; }
# summary.txt（key=value）から値を読む。無ければ空
kv() { awk -v k="$1" 'index($0, k "=") == 1 { print substr($0, length(k) + 2); exit }' "$2" 2>/dev/null; }
# 数値の比較（awk）。例: num_ok "$x" ">= 10"
num_ok() { [ -n "$1" ] && awk -v x="$1" "BEGIN { exit !(x $2) }"; }

say "============================================================================="
say " 受信部（mv-receiver）のループバック検証（ステップ1a、検証専用）"
say "============================================================================="

# -----------------------------------------------------------------------------
# 1) 前提の確認（読み取りのみ）
# -----------------------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "root で実行してください（sudo bash $0）。hugepages の一時確保と、MTL の kernel socket（SO_BINDTODEVICE 等）に root 権限が要ります。"
[ -f "${RX_DIR}/Makefile" ] || die "受信部のソースが見つかりません: ${RX_DIR}"
[ -f "$TX_SRC" ] || die "送信プログラムのソースが見つかりません: ${TX_SRC}"
[ -d "$SAMPLES" ] || die "試験用 SDP が見つかりません: ${SAMPLES}"
[ -d "$PREFIX" ] || die "${PREFIX} がありません。先に setup/verify-environment.sh を実行してください。"
for c in gcc make pkg-config timeout nice; do
    command -v "$c" >/dev/null 2>&1 || die "${c} が見つかりません。"
done
[ -f "$HP_NR" ] || die "${HP_NR} がありません（2MiB の hugepages を使えないカーネル構成）。"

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
    if command -v git >/dev/null 2>&1 && git -C "$REPO_DIR" rev-parse --short HEAD >/dev/null 2>&1; then
        say "リポジトリ          : $(git -C "$REPO_DIR" rev-parse --short HEAD)"
    fi
    say "設定                : RUN_S=${RUN_S} SETTLE_S=${SETTLE_S} SCENARIOS=\"${SCENARIOS}\" HUGEPAGES_2M=${HUGEPAGES_2M} MEM_RESERVE_MB=${MEM_RESERVE_MB}"
    say "lcore               : 指定しない（2 つの MTL プロセスの lcore は MTL の共有メモリの管理に任せる）"
} | tee "${OUT}/env.txt"

[ "$LO_UP" -eq 1 ] || die "lo が UP になっていません。本スクリプトはネットワーク設定を変更しないため、ここで止めます。"
[ "$LO_HAS_127" -eq 1 ] || say "注意: /proc/net/fib_trie に 127.0.0.1 が見つかりません。MTL の初期化で失敗する可能性があります。"

# -----------------------------------------------------------------------------
# 2) ビルド
# -----------------------------------------------------------------------------
hr
say "ビルド: ${WORK_DIR}"
MTL_FLAGS=$(pkg-config --cflags --libs mtl)
{
    echo "+ make -C ${RX_DIR} BUILD=${WORK_DIR} RPATH_FLAGS=... ${TEST_BIN} ${CHK_BIN} ${RX_BIN}"
    make -C "$RX_DIR" BUILD="$WORK_DIR" RPATH_FLAGS="$RPATH_FLAGS" "$TEST_BIN" "$CHK_BIN" "$RX_BIN" || exit 1
    echo "+ gcc -std=gnu11 -O2 -g -Wall -Wextra -I${RX_DIR}/src -o ${TX_BIN} ${TX_SRC} mv_sdp.c mv_netvsc_guard.c ${MTL_FLAGS} -lpthread -lm ${RPATH_FLAGS}"
    # shellcheck disable=SC2086  # pkg-config の出力と RPATH_FLAGS は空白で区切って渡す
    gcc -std=gnu11 -O2 -g -Wall -Wextra -I"${RX_DIR}/src" -o "$TX_BIN" "$TX_SRC" \
        "${RX_DIR}/src/mv_sdp.c" "${RX_DIR}/src/mv_netvsc_guard.c" $MTL_FLAGS -lpthread -lm $RPATH_FLAGS
} >"${OUT}/build.log" 2>&1
BUILD_RC=$?
say "  コンパイラ警告: $(grep -c ': warning:' "${OUT}/build.log") 件（${OUT}/build.log）"
if [ "$BUILD_RC" -ne 0 ]; then
    tail -n 40 "${OUT}/build.log"
    die "ビルドに失敗しました（${OUT}/build.log）。"
fi

# 判定の記録
declare -A RESULT REASON
set_result() { RESULT[$1]=$2; REASON[$1]=$3; }

# -----------------------------------------------------------------------------
# 3) 確認1・確認6（MTL を初期化しない）
# -----------------------------------------------------------------------------
hr
say "確認1・確認6: SDP の解釈と受理判定（MTL 不要）"
"$TEST_BIN" "$SAMPLES" >"${OUT}/test_sdp.txt" 2>&1
TEST_RC=$?
say "  単体試験: $(tail -n 1 "${OUT}/test_sdp.txt")（${OUT}/test_sdp.txt）"

# 付録F の 4 本から取り出した値（報告用）
"$CHK_BIN" --kv "${SAMPLES}"/appf-*.sdp >"${OUT}/appf-sdp.txt" 2>&1
APPF_RC=$?
say "  付録F の 4 本: mv-sdp-check の終了コード ${APPF_RC}（0=すべて受理。${OUT}/appf-sdp.txt）"
grep -E '^(file|video|audio)\.?(a|b)?\.(dst|src|port|mid)=|^file=|\.(pm|ptime_raw|ptime_us|channels|out_rate_hz|field_height)=' \
    "${OUT}/appf-sdp.txt" | sed 's/^/    /'

# mv-receiver の --check-sdp で、受理・拒否と終了コードを確かめる（MTL は初期化しない）
check_sdp() { # $1=ファイル $2=期待（accept|reject） $3...=追加の引数
    local f="$1" expect="$2" kind opt rc
    shift 2
    case "$(basename "$f")" in
        *-video-*) opt=--video-sdp ;;
        *-audio-*) opt=--audio-sdp ;;
        *) return 0 ;;
    esac
    local log="${OUT}/check-sdp/$(basename "$f" .sdp)$( [ $# -gt 0 ] && echo -strict ).txt"
    "$RX_BIN" --check-sdp --port-a kernel:lo "$opt" "$f" "$@" >"$log" 2>&1
    rc=$?
    kind="$(basename "$f")$( [ $# -gt 0 ] && echo "（$*）" )"
    if [ "$expect" = accept ] && [ "$rc" -eq 0 ]; then
        echo "OK   受理 ${kind}"
    elif [ "$expect" = reject ] && [ "$rc" -eq 2 ] && grep -q '拒否の理由' "$log"; then
        echo "OK   拒否 ${kind}: $(grep -m1 '拒否の理由' "$log" | sed 's/^ *拒否の理由: //')"
    else
        echo "NG   ${kind}: 期待 ${expect}、終了コード ${rc}"
    fi
}
mkdir -p "${OUT}/check-sdp"
{
    for f in "${SAMPLES}"/appf-*.sdp "${SAMPLES}"/ok-*.sdp "${SAMPLES}"/lb-*.sdp; do check_sdp "$f" accept; done
    for f in "${SAMPLES}"/ng-*.sdp; do check_sdp "$f" reject; done
    check_sdp "${SAMPLES}/ok-video-no-source-filter.sdp" reject --strict-sdp
} >"${OUT}/check-sdp.txt"
CHK_NG=$(grep -c '^NG' "${OUT}/check-sdp.txt")
say "  mv-receiver --check-sdp: $(grep -c '^OK' "${OUT}/check-sdp.txt") 件 OK、${CHK_NG} 件 NG（${OUT}/check-sdp.txt）"
grep '^OK   拒否\|^NG' "${OUT}/check-sdp.txt" | sed 's/^/    /'

if [ "$TEST_RC" -eq 0 ] && [ "$APPF_RC" -eq 0 ]; then
    set_result C1 PASS "付録F の 4 本を受理し、A／B のグループ・source IP・ポート・フォーマットが期待どおり（test_sdp.txt、appf-sdp.txt）"
else
    set_result C1 FAIL "単体試験の終了コード ${TEST_RC}、mv-sdp-check の終了コード ${APPF_RC}"
fi
if [ "$CHK_NG" -eq 0 ] && [ "$TEST_RC" -eq 0 ]; then
    set_result C6 PASS "対応範囲外の SDP をすべて理由つきで拒否し、受理すべきものはすべて受理（check-sdp.txt）"
else
    set_result C6 FAIL "check-sdp で NG ${CHK_NG} 件、または単体試験が失敗"
fi

# -----------------------------------------------------------------------------
# 4) 安全確認（読み取りのみ。MTL は初期化しない）
# -----------------------------------------------------------------------------
hr
"$RX_BIN" --video-sdp "${SAMPLES}/lb-video-bpm-refclk55.sdp" --port-a kernel:lo --preflight \
    >"${OUT}/preflight-receiver.txt" 2>&1
PF_RX=$?
"$TX_BIN" --video-sdp "${SAMPLES}/lb-video-bpm-refclk55.sdp" --port-a kernel:lo --preflight \
    >"${OUT}/preflight-tx.txt" 2>&1
PF_TX=$?
sed -n '/安全確認/,$p' "${OUT}/preflight-receiver.txt"
[ "$PF_RX" -eq 0 ] && [ "$PF_TX" -eq 0 ] ||
    die "安全確認で中止しました（${OUT}/preflight-receiver.txt、preflight-tx.txt）。hugepages もネットワーク設定も変更していません。"
if [ "$PREFLIGHT_ONLY" = "1" ]; then
    hr
    say "PREFLIGHT_ONLY=1 のため、ここで終了します（hugepages も MTL も触っていません）。"
    say "確認1: ${RESULT[C1]} / 確認6: ${RESULT[C6]}"
    say "保存先: ${OUT}"
    exit 0
fi

# -----------------------------------------------------------------------------
# 5) hugepages の一時確保（足りていれば何もしない）
# -----------------------------------------------------------------------------
hr
hp_nr=$(cat "$HP_NR")
hp_free=$(cat "${HP_DIR}/free_hugepages")
say "hugepages（2MiB）: 現在 nr=${hp_nr} free=${hp_free}、目標 free>=${HUGEPAGES_2M}（受信部と送信の 2 プロセスで使う）"
if [ "$hp_free" -ge "$HUGEPAGES_2M" ]; then
    say "  足りているため変更しません。"
else
    avail_mb=$(( $(meminfo_kb MemAvailable) / 1024 ))
    need=$HUGEPAGES_2M
    add=$(( need - hp_free ))
    if [ $(( avail_mb - add * 2 )) -lt "$MEM_RESERVE_MB" ]; then
        need=$HUGEPAGES_MIN
        add=$(( need - hp_free ))
        say "  メモリに余裕がないため、目標を ${need} ページに下げます（MemAvailable ${avail_mb} MiB）。"
    fi
    if [ "$add" -gt 0 ] && [ $(( avail_mb - add * 2 )) -lt "$MEM_RESERVE_MB" ]; then
        die "hugepages を ${add} ページ（$(( add * 2 )) MiB）増やすと、OS 用に残すメモリ（${MEM_RESERVE_MB} MiB）を割り込みます（MemAvailable ${avail_mb} MiB）。"
    fi
    if [ "$add" -gt 0 ]; then
        HP_ORIG=$hp_nr
        echo "$HP_ORIG" >"${OUT}/hugepages-orig.txt"
        say "  一時的に nr_hugepages を ${hp_nr} → $(( hp_nr + add )) にします（終了時に ${HP_ORIG} へ戻します）。"
        say "  ※ 万一戻らなかった場合: echo ${HP_ORIG} | sudo tee ${HP_NR}"
        HP_CHANGED=1
        echo $(( hp_nr + add )) >"$HP_NR" || die "nr_hugepages に書けませんでした。"
        hp_free=$(cat "${HP_DIR}/free_hugepages")
        say "  確保後: nr=$(cat "$HP_NR") free=${hp_free}"
        [ "$hp_free" -ge "$HUGEPAGES_MIN" ] || die "hugepages を ${HUGEPAGES_MIN} ページ確保できませんでした（free=${hp_free}。メモリの断片化の可能性）。"
    fi
fi

# -----------------------------------------------------------------------------
# 6) 受信の試験
# -----------------------------------------------------------------------------
# 映像・音声の判定。結果を SC_V／SC_A（PASS|FAIL）と SC_NOTE に入れる
judge_video() { # $1=summary $2=出力先
    local s="$1" fails=() exp fields rate
    exp=$(kv video1.expected_rate "$s")
    fields=$(kv video1.fields "$s")
    rate=$(kv video1.rate_fps "$s")
    num_ok "$fields" ">= ${RUN_S} * ${exp:-0} * 0.8" || fails+=("フィールド数 ${fields:-なし}（期待 ${RUN_S} 秒 × ${exp} の 8 割以上）")
    num_ok "$rate" ">= ${exp:-0} * 0.98 && x <= ${exp:-0} * 1.02" || fails+=("受信レート ${rate:-なし}/s（期待 ${exp} ±2%）")
    [ "$(kv video1.field_lines_min "$s")" = 540 ] && [ "$(kv video1.field_lines_max "$s")" = 540 ] ||
        fails+=("フィールドのライン数 $(kv video1.field_lines_min "$s")〜$(kv video1.field_lines_max "$s")（期待 540）")
    [ "$(kv video1.height_full_max "$s")" = 1080 ] || fails+=("st_frame.height $(kv video1.height_full_max "$s")（期待 1080）")
    [ "$(kv video1.data_size "$s")" = 2592000 ] && [ "$(kv video1.linesize "$s")" = 4800 ] ||
        fails+=("data_size $(kv video1.data_size "$s")／linesize $(kv video1.linesize "$s")（期待 2592000／4800、付録F-5）")
    [ "$(kv video1.parity_errors "$s")" = 0 ] || fails+=("第1／第2の並びの乱れ $(kv video1.parity_errors "$s") 件")
    [ "$(kv video1.rtp_grid_errors "$s")" = 0 ] || fails+=("rtp_timestamp の周期外れ $(kv video1.rtp_grid_errors "$s") 件")
    num_ok "$(kv video1.incomplete "$s")" "<= ${fields:-0} * 0.01" || fails+=("欠けたフィールド $(kv video1.incomplete "$s") 件（1% 超）")
    [ ${#fails[@]} -eq 0 ] && SC_V=PASS || SC_V=FAIL
    {
        echo "  映像: ${SC_V}  フィールド ${fields:-?}（第1 $(kv video1.fields_first "$s")／第2 $(kv video1.fields_second "$s")）、${rate:-?}/s、ライン $(kv video1.field_lines_max "$s")、height $(kv video1.height_full_max "$s")、欠け $(kv video1.incomplete "$s")、並びの乱れ $(kv video1.parity_errors "$s")、周期外れ $(kv video1.rtp_grid_errors "$s")、飛び $(kv video1.rtp_skipped_fields "$s")"
        for x in "${fails[@]}"; do echo "    FAIL: $x"; done
    } | tee -a "$2"
}
judge_audio() { # $1=summary $2=出力先 $3=期待 ptime（µs） $4=作り直しを期待するか（0|1）
    local s="$1" fails=() rate exp used fb mis p1 p2
    rate=$(kv audio.rate_hz "$s")
    exp=$(kv audio.expected_rate_hz "$s")
    used=$(kv audio.ptime_us_used "$s")
    fb=$(kv audio.ptime_fallbacks "$s")
    mis=$(kv audio.len_mismatch "$s")
    p1=$(kv audio.peak_dbfs_ch1 "$s")
    p2=$(kv audio.peak_dbfs_ch2 "$s")
    num_ok "$(kv audio.frames "$s")" "> 0" || fails+=("音声フレームを受信していない")
    num_ok "$rate" ">= ${exp:-0} * 0.99 && x <= ${exp:-0} * 1.01" || fails+=("サンプルレート ${rate:-なし} Hz（期待 ${exp} ±1%）")
    [ "$used" = "$3" ] || fails+=("受信に使った ptime ${used:-なし} µs（期待 $3）")
    if [ "$4" = 1 ]; then
        num_ok "$fb" ">= 1" || fails+=("ptime の作り直しが起きていない（${fb:-なし} 回）")
    else
        [ "$mis" = 0 ] || fails+=("1 パケットの長さの不一致 ${mis:-なし} 件")
    fi
    num_ok "$p1" ">= -6.52 && x <= -5.52" || fails+=("ch1 のピーク ${p1:-なし} dBFS（期待 −6.02 ±0.5。先頭 ch の取り出し）")
    num_ok "$p2" ">= -12.54 && x <= -11.54" || fails+=("ch2 のピーク ${p2:-なし} dBFS（期待 −12.04 ±0.5）")
    [ ${#fails[@]} -eq 0 ] && SC_A=PASS || SC_A=FAIL
    {
        echo "  音声: ${SC_A}  フレーム $(kv audio.frames "$s")、${rate:-?} Hz、ptime SDP $(kv audio.ptime_us_sdp "$s") µs → 受信 ${used:-?} µs（作り直し ${fb:-?} 回、長さ不一致 ${mis:-?}）、ch $(kv audio.channels_in "$s")→$(kv audio.channels_out "$s")、ピーク ch1 ${p1:-?} / ch2 ${p2:-?} dBFS、rtp の飛び $(kv audio.rtp_gaps "$s")"
        for x in "${fails[@]}"; do echo "    FAIL: $x"; done
    } | tee -a "$2"
}
judge_nosig() { # $1=summary $2=video1|audio（summary のキーの接頭辞。ステップ1b で映像は系統番号つき）$3=出力先
    local s="$1" k="$2" ev dl st
    ev=$(kv "${k}.no_signal_events" "$s")
    dl=$(kv "${k}.no_signal_delay_ms" "$s")
    st=$(kv "${k}.state_final" "$s")
    if num_ok "$ev" ">= 1" && num_ok "$dl" ">= 900 && x <= 1600" && [ "$st" = no_signal ]; then
        SC_N=PASS
    else
        SC_N=FAIL
    fi
    echo "  ${k} の信号なし: ${SC_N}  受信中→信号なし ${ev:-?} 回、最後の到着から判定まで ${dl:-?} ms（期待 900〜1600）、最終状態 ${st:-?}" | tee -a "$3"
}

# 試験 1 つ。$1=名前 $2=受信の映像 SDP（- で無し）$3=受信の音声 SDP $4=送信の映像 SDP $5=送信の音声 SDP
#             $6=期待 ptime（µs）$7=作り直しを期待（0|1）$8=フィールドの保存（0|1）
run_scenario() {
    local name="$1" rv="$2" ra="$3" tv="$4" ta="$5" exp_pt="$6" exp_fb="$7" dump="$8"
    local d="${OUT}/${name}" rargs=() targs=() i rc tx_rc
    mkdir -p "$d"
    # 判定に至らなかった場合は FAIL として残す（判定できれば下で上書きする）
    if [ "$rv" != - ]; then SC_V=FAIL; SC_NV=FAIL; fi
    if [ "$ra" != - ]; then SC_A=FAIL; SC_NA=FAIL; fi
    hr
    say "${name}: 受信 映像=$(basename "$rv") 音声=$(basename "$ra") ／ 送信 映像=$(basename "$tv") 音声=$(basename "$ta")"
    # 共有メモリ（ステップ1b）は検証用の名前で作り、終了時に消す（/dev/shm に残さない）
    rargs=(--port-a kernel:lo --stats-interval 5 --stats-json "${d}/stats.jsonl" --summary "${d}/summary.txt"
           --ipc-prefix mv-verify --ipc-unlink)
    [ "$rv" != - ] && rargs+=(--video-sdp "$rv" --field-log "${d}/fields.csv")
    [ "$ra" != - ] && rargs+=(--audio-sdp "$ra")
    [ "$dump" = 1 ] && rargs+=(--dump-dir "${d}/dump" --dump-fields 2)
    targs=(--port-a kernel:lo --seconds "$RUN_S")
    [ "$tv" != - ] && targs+=(--video-sdp "$tv")
    [ "$ta" != - ] && targs+=(--audio-sdp "$ta")

    (
        cd "$d" || exit 3
        exec timeout -k 10 $(( RUN_S + 300 )) nice -n 10 "$RX_BIN" "${rargs[@]}"
    ) >"${d}/receiver.log" 2>&1 &
    RX_PID=$!
    # 受信部の MTL 初期化を待つ（「受信を開始」が出るまで。最大 90 秒）
    for i in $(seq 1 90); do
        grep -q '受信を開始' "${d}/receiver.log" 2>/dev/null && break
        kill -0 "$RX_PID" 2>/dev/null || break
        sleep 1
    done
    if ! grep -q '受信を開始' "${d}/receiver.log" 2>/dev/null; then
        say "  受信部が起動しませんでした。受信部のログ（末尾 30 行）:"
        tail -n 30 "${d}/receiver.log" | sed 's/^/    /'
        cleanup_rx
        SC_RESULT=FAIL
        return
    fi
    say "  受信部を起動しました（${i} 秒）。送信を ${RUN_S} 秒行います。"
    (
        cd "$d" || exit 3
        exec timeout -k 10 $(( RUN_S + 120 )) nice -n 10 "$TX_BIN" "${targs[@]}"
    ) >"${d}/tx.log" 2>&1
    tx_rc=$?
    say "  送信の終了コード: ${tx_rc}（$(grep -E '^tx\.(video[0-9]\.fields|audio\.frames)=' "${d}/tx.log" | tr '\n' ' ')）"
    say "  送信を止めました。${SETTLE_S} 秒待ってから受信部を止めます（信号なしの判定を見るため）。"
    sleep "$SETTLE_S"
    cleanup_rx
    rc=$RX_RC
    say "  受信部の終了コード: ${rc}"
    say "  hugepages（2MiB）: free=$(cat "${HP_DIR}/free_hugepages")（試験後）"

    local s="${d}/summary.txt" ok=1
    : >"${d}/judge.txt"
    if [ ! -s "$s" ]; then
        say "  集計（summary.txt）がありません。受信部のログ（末尾 30 行）:"
        tail -n 30 "${d}/receiver.log" | sed 's/^/    /'
        SC_RESULT=FAIL
        return
    fi
    if [ "$tx_rc" -ne 0 ]; then
        say "  送信プログラムが失敗しました。送信のログ（末尾 20 行）:"
        tail -n 20 "${d}/tx.log" | sed 's/^/    /'
        ok=0
    fi
    if [ "$rv" != - ]; then
        judge_video "$s" "${d}/judge.txt"; [ "$SC_V" = PASS ] || ok=0
        judge_nosig "$s" video1 "${d}/judge.txt"; SC_NV=$SC_N; [ "$SC_N" = PASS ] || ok=0
    fi
    if [ "$ra" != - ]; then
        judge_audio "$s" "${d}/judge.txt" "$exp_pt" "$exp_fb"; [ "$SC_A" = PASS ] || ok=0
        judge_nosig "$s" audio "${d}/judge.txt"; SC_NA=$SC_N; [ "$SC_N" = PASS ] || ok=0
    fi
    [ "$ok" -eq 1 ] && SC_RESULT=PASS || SC_RESULT=FAIL
    say "  ${name}: ${SC_RESULT}"
}

# 受信部を SIGTERM で止め、終了を待つ（最大 30 秒。超えたら SIGKILL）
cleanup_rx() {
    RX_RC=""
    [ -n "$RX_PID" ] || return
    kill -TERM "$RX_PID" 2>/dev/null
    local i
    for i in $(seq 1 30); do
        kill -0 "$RX_PID" 2>/dev/null || break
        sleep 1
    done
    if kill -0 "$RX_PID" 2>/dev/null; then
        say "  受信部が 30 秒以内に終わらないため SIGKILL で止めます。"
        kill -KILL "$RX_PID" 2>/dev/null
    fi
    wait "$RX_PID" 2>/dev/null
    RX_RC=$?
    RX_PID=""
}

declare -A SCR SCV SCA SCNV SCNA
for sc in $SCENARIOS; do
    SC_RESULT=FAIL; SC_V=-; SC_A=-; SC_NV=-; SC_NA=-
    case "$sc" in
        R1) run_scenario R1 "${SAMPLES}/lb-video-bpm-refclk55.sdp" "${SAMPLES}/lb-audio-ptime012.sdp" \
                "${SAMPLES}/lb-video-bpm-refclk55.sdp" "${SAMPLES}/lb-audio-ptime012.sdp" 125 0 1 ;;
        R2) run_scenario R2 "${SAMPLES}/lb-video-gpm-refclk127.sdp" "${SAMPLES}/lb-audio-ptime0125.sdp" \
                "${SAMPLES}/lb-video-gpm-refclk127.sdp" "${SAMPLES}/lb-audio-ptime0125.sdp" 125 0 0 ;;
        R3) run_scenario R3 "${SAMPLES}/lb-video-bpm-refclk55.sdp" "${SAMPLES}/lb-audio-ptime1.sdp" \
                "${SAMPLES}/lb-video-bpm-refclk55.sdp" "${SAMPLES}/lb-audio-ptime1.sdp" 1000 0 0 ;;
        R4) run_scenario R4 - "${SAMPLES}/lb-audio-ptime-mismatch.sdp" \
                - "${SAMPLES}/lb-audio-ptime0125.sdp" 125 1 0 ;;
        *) say "不明な試験 ${sc} は飛ばします。"; continue ;;
    esac
    SCR[$sc]=$SC_RESULT; SCV[$sc]=$SC_V; SCA[$sc]=$SC_A; SCNV[$sc]=$SC_NV; SCNA[$sc]=$SC_NA
done

cleanup  # hugepages をここで戻す（EXIT でも呼ばれる）

# -----------------------------------------------------------------------------
# 7) 判定のまとめ
# -----------------------------------------------------------------------------
r() { echo "${1:-未実施}"; }
both() { # 2 つとも PASS なら PASS、どちらかが FAIL なら FAIL、それ以外は未実施
    if [ "${1:-}" = PASS ] && [ "${2:-}" = PASS ]; then echo PASS
    elif [ "${1:-}" = FAIL ] || [ "${2:-}" = FAIL ]; then echo FAIL
    else echo 未実施; fi
}
C2=$(both "${SCV[R1]:-}" "${SCV[R2]:-}")
C3a=$(both "${SCA[R1]:-}" "${SCA[R2]:-}")
C3=$(both "$C3a" "${SCA[R3]:-}")
C4=$(both "${SCR[R1]:-}" "${SCR[R2]:-}")
C7=PASS
n7=0
for sc in $SCENARIOS; do
    for x in "${SCNV[$sc]:-}" "${SCNA[$sc]:-}"; do
        case "$x" in PASS) n7=$((n7 + 1)) ;; FAIL) C7=FAIL ;; esac
    done
done
[ "$n7" -eq 0 ] && [ "$C7" = PASS ] && C7=未実施

{
    hr
    say " 判定（ステップ1a の確認項目）"
    hr
    say "確認1 SDP の解釈（付録F の 4 本）                     : ${RESULT[C1]}  ${REASON[C1]}"
    say "確認2 GPM・BPM の受信（AC-VID-08）                    : ${C2}  R1=BPM $(r "${SCV[R1]:-}")／R2=GPM $(r "${SCV[R2]:-}")"
    say "確認3 ptime 0.12／0.125／1 の受信（AC-AUD-03）        : ${C3}  R1=0.12 $(r "${SCA[R1]:-}")／R2=0.125 $(r "${SCA[R2]:-}")／R3=1 $(r "${SCA[R3]:-}")"
    say "確認4 ts-refclk の異なる SDP を拒否しない（AC-VID-10）: ${C4}  R1=映像ドメイン55＋音声ドメイン127 $(r "${SCR[R1]:-}")／R2=映像ドメイン127（GM 全ゼロ）＋音声ドメイン55 $(r "${SCR[R2]:-}")"
    say "確認5 A系停止時の 2 ポート受信の継続（AC-VID-02、AC-AUD-02）: VMでは実施不可"
    say "      理由: MTL はセッションの 2 ポートをポート名で対応付ける（lib/src/mt_util.c mt_build_port_map）。"
    say "            kernel:lo を P と R の両方に指定すると同じポートに対応付けられてセッションの作成に失敗する。"
    say "            lo 以外に安全に使えるインターフェースが無い（SSH の NIC 1 つ。追加・設定変更は禁止）。"
    say "            → 実機（2 ポート）で行う。手順は SETUP.md「ステップ1a」の実機での確認を参照"
    say "確認6 対応範囲外の SDP の拒否と理由（FR-VID-03）      : ${RESULT[C6]}  ${REASON[C6]}"
    say "確認7 送信停止で「信号なし」（FR-GUI-11）             : ${C7}  映像・音声それぞれ、約 1 秒で 受信中→信号なし"
    say "追加  SDP と実ストリームの ptime の食い違い（IF-AUD-04）: $(r "${SCR[R4]:-}")  R4（SDP は 1ms、実ストリームは 125µs）"
    hr
    say "各試験の詳細: ${OUT}/R*/judge.txt、receiver.log（受信部の出力・定期統計）、tx.log、summary.txt、stats.jsonl"
} | tee "${OUT}/report.txt"

say "保存先: ${OUT}"
say "  env.txt / build.log / test_sdp.txt / appf-sdp.txt / check-sdp.txt / preflight-*.txt / report.txt"
say "  R1〜R4/  receiver.log・tx.log・summary.txt・stats.jsonl・fields.csv・judge.txt（R1 は dump/ に 2 フィールド）"

FAILS=0
for x in "${RESULT[C1]}" "${RESULT[C6]}" "$C2" "$C3" "$C4" "$C7" "${SCR[R4]:-}"; do
    [ "$x" = FAIL ] && FAILS=$((FAILS + 1))
done
[ "$FAILS" -eq 0 ] && exit 0 || exit 1
