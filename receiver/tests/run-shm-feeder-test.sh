#!/usr/bin/env bash
# =============================================================================
# run-shm-feeder-test.sh ― shm-feeder（合成部への試験入力）の単体試験（ステップ1d、検証専用）
#
# 実行方法（リポジトリの最上位で）:
#   sudo bash receiver/tests/run-shm-feeder-test.sh
#   sudo PREFLIGHT_ONLY=1 bash receiver/tests/run-shm-feeder-test.sh   （ビルドだけ）
#
# MTL もネットワークも使わない（hugepages も触らない）。gcc と make があれば動く。
#
# やること:
#   1) ビルド: shm-feeder と mv-ipc-consumer（ステップ1b の検証用の受け側）を
#      /opt/multiviewer-verify/receiver-1d/ に作る
#   2) 試験1（既定 30 秒）: shm-feeder が映像 4 系統＋音声を書き、mv-ipc-consumer が 59.94Hz の自分の
#      時計で読む。次を確かめる:
#        - 4 系統とも 59.940 フィールド/秒（受け側で見た到着レート、±0.1%）
#        - 欠け 0、系統番号の一致（共有メモリの名前・ヘッダ・スロット・画素の印）
#        - 第1／第2の並びの乱れ 0、rtp_timestamp の逆行 0（と周期外れ 0。1501／1502 の交互）
#        - 形式（1920×540、linesize 4,800、2,592,000 バイト、interlace）
#        - 音声 48kHz・2ch、ピーク ch1 −6.02 dBFS・ch2 −12.04 dBFS、rtp の飛び 0
#        - shm-feeder の CPU が 1 CPU 未満（映像 4 系統＋音声。getrusage と /proc の両方で測る）
#   3) 試験2（STOP_TEST=1、既定で行う。約 14 秒）: 系統2 と音声の書き込みを 6 秒で止め、受け側が
#      約 200ms で「保持不可」と判断すること（FR-CMP-12）、shm-feeder が約 1 秒で受信状態を
#      「信号なし」にすること（FR-GUI-11 の模擬）、他の系統は影響を受けないことを確かめる
#      （ステップ2 で合成部の確認に --stop を使うための、shm-feeder 自身の確認）
#
# やらないこと: ネットワーク設定の変更、hugepages の変更、再起動、サービスの停止、パッケージの導入、
#   永続設定の書き込み、/opt/multiviewer/ の作成。/dev/shm には試験中だけ mv-feeder-test-video1〜4・
#   mv-feeder-test-audio（合計 約 84MB）を作り、終了時に消す。
#
# 環境変数（省略可）:
#   FEEDER_RUN_S   試験1 で受け側が読む秒数（既定 30）
#   STOP_TEST      1 で試験2 を行う（既定 1）
#   PREFLIGHT_ONLY 1 でビルドだけ
#
# ログの保存先: /opt/multiviewer-verify/logs/shm-feeder-<日時>
# 終了コード: 0=すべて PASS / 1=FAIL あり / 3=準備失敗
# =============================================================================
set -u
set -o pipefail

VERIFY_ROOT="/opt/multiviewer-verify"
WORK_DIR="${VERIFY_ROOT}/receiver-1d"
TS="$(date +%Y%m%d-%H%M%S)"
OUT="${VERIFY_ROOT}/logs/shm-feeder-${TS}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RX_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
FEEDER_BIN="${WORK_DIR}/shm-feeder"
CON_BIN="${WORK_DIR}/mv-ipc-consumer"
PREFIX_SHM="mv-feeder-test"
FEEDER_RUN_S="${FEEDER_RUN_S:-30}"
STOP_TEST="${STOP_TEST:-1}"
PREFLIGHT_ONLY="${PREFLIGHT_ONLY:-0}"
FEEDER_PID=""
CON_PID=""

say() { printf '%s\n' "$*"; }
hr() { say "-----------------------------------------------------------------------------"; }
die() { say ""; say "中止: $*"; exit 3; }
kv() { awk -v k="$1" 'index($0, k "=") == 1 { print substr($0, length(k) + 2); exit }' "$2" 2>/dev/null; }
num_ok() { [ -n "$1" ] && awk -v x="$1" "BEGIN { exit !(x $2) }"; }
now_s() { date +%s.%N; }
# 時刻の計算は printf で桁を指定して出す（awk の print は %.6g で丸める）
t_diff() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.3f\n", b - a }'; }
proc_ticks() { [ -n "$1" ] && awk '{ printf "%.0f\n", $14 + $15 }' "/proc/$1/stat" 2>/dev/null || echo ""; }
shm_clean() { rm -f /dev/shm/"${PREFIX_SHM}"-video1 /dev/shm/"${PREFIX_SHM}"-video2 /dev/shm/"${PREFIX_SHM}"-video3 \
    /dev/shm/"${PREFIX_SHM}"-video4 /dev/shm/"${PREFIX_SHM}"-audio; }
stop_bg() { # $1=PID
    [ -n "$1" ] || return 0
    kill -TERM "$1" 2>/dev/null
    for _ in $(seq 1 25); do kill -0 "$1" 2>/dev/null || break; sleep 0.2; done
    kill -KILL "$1" 2>/dev/null
    wait "$1" 2>/dev/null
}
cleanup() {
    stop_bg "$CON_PID"; CON_PID=""
    stop_bg "$FEEDER_PID"; FEEDER_PID=""
    shm_clean
}
trap cleanup EXIT
trap 'say ""; say "中断されました。"; exit 130' INT TERM

say "============================================================================="
say " shm-feeder（合成部への試験入力）の単体試験（ステップ1d、検証専用）"
say "============================================================================="
[ "$(id -u)" -eq 0 ] || die "root で実行してください（sudo bash $0）。${VERIFY_ROOT} に書き込みます。"
for c in gcc make awk; do command -v "$c" >/dev/null 2>&1 || die "${c} が見つかりません。"; done
[ -f "${RX_DIR}/tests/shm-feeder.c" ] || die "shm-feeder のソースが見つかりません: ${RX_DIR}/tests/shm-feeder.c"
[[ "$FEEDER_RUN_S" =~ ^[0-9]+$ ]] && [ "$FEEDER_RUN_S" -ge 10 ] || die "FEEDER_RUN_S は 10 以上の整数にしてください。"
SHM_FREE_KB=$(df -Pk /dev/shm 2>/dev/null | awk 'NR == 2 { print $4 }')
[ "${SHM_FREE_KB:-0}" -ge 204800 ] || die "/dev/shm の空きが 200 MiB 未満です。"
mkdir -p "$OUT" "$WORK_DIR" || die "${OUT} または ${WORK_DIR} を作れません。"
CLK_TCK=$(getconf CLK_TCK 2>/dev/null || echo 100)
NCPU=$(nproc 2>/dev/null || echo 1)
{
    say "日時      : $(date '+%Y-%m-%d %H:%M:%S %z')"
    say "ホスト    : $(uname -n)  カーネル $(uname -r)"
    say "CPU       : ${NCPU} 個（$(awk -F: '/model name/ { sub(/^ +/, "", $2); print $2; exit }' /proc/cpuinfo)）"
    say "メモリ    : MemTotal $(( $(awk '$1 == "MemTotal:" { print $2 }' /proc/meminfo) / 1024 )) MiB"
    say "gcc       : $(gcc --version 2>/dev/null | head -n1)"
    say "設定      : FEEDER_RUN_S=${FEEDER_RUN_S} STOP_TEST=${STOP_TEST}"
    say "共有メモリ: /dev/shm/${PREFIX_SHM}-video1〜4、/dev/shm/${PREFIX_SHM}-audio（試験中のみ）"
    if command -v git >/dev/null 2>&1 && git -C "$RX_DIR" rev-parse --short HEAD >/dev/null 2>&1; then
        say "リポジトリ: $(git -C "$RX_DIR" rev-parse --short HEAD)"
    fi
} | tee "${OUT}/env.txt"
shm_clean

hr
say "ビルド: ${WORK_DIR}"
make -C "$RX_DIR" BUILD="$WORK_DIR" "$FEEDER_BIN" "$CON_BIN" >"${OUT}/build.log" 2>&1
BUILD_RC=$?
say "  コンパイラ警告: $(grep -c ': warning:' "${OUT}/build.log") 件（${OUT}/build.log）"
grep ': warning:' "${OUT}/build.log" | head -n 20 | sed 's/^/    /'
if [ "$BUILD_RC" -ne 0 ]; then tail -n 40 "${OUT}/build.log"; die "ビルドに失敗しました。"; fi
"$FEEDER_BIN" --help >"${OUT}/feeder-help.txt" 2>&1
if [ "$PREFLIGHT_ONLY" = "1" ]; then
    say "PREFLIGHT_ONLY=1 のため、ビルドだけで終了します。保存先: ${OUT}"
    exit 0
fi

# 1 回の試験。$1=名前 $2=受け側が読む秒数 $3以降=shm-feeder の追加の引数
# shm-feeder を起動 →「供給を開始しました」を待つ → 受け側を $2 秒 → shm-feeder の終了を待つ
run_feed() {
    local name="$1" csec="$2" d="${OUT}/$1" i t0 ta tb f1 f2
    shift 2
    mkdir -p "$d"
    shm_clean
    FEED_CPU_PROC=""
    "$FEEDER_BIN" --prefix "$PREFIX_SHM" --duration $(( csec + 4 )) --mode 0600 --unlink \
        --summary "${d}/feeder.txt" --events "${d}/feeder-events.txt" "$@" >"${d}/feeder.log" 2>&1 &
    FEEDER_PID=$!
    for i in $(seq 1 50); do
        grep -q '供給を開始しました' "${d}/feeder.log" 2>/dev/null && break
        kill -0 "$FEEDER_PID" 2>/dev/null || break
        sleep 0.1
    done
    if ! grep -q '供給を開始しました' "${d}/feeder.log" 2>/dev/null; then
        say "  shm-feeder が始まりませんでした:"; tail -n 20 "${d}/feeder.log" | sed 's/^/    /'
        stop_bg "$FEEDER_PID"; FEEDER_PID=""
        return 1
    fi
    t0=$(now_s)
    nice -n 10 "$CON_BIN" --prefix "$PREFIX_SHM" --duration "$csec" --wait 5 --hold-ms 200 \
        --summary "${d}/consumer.txt" --events "${d}/consumer-events.txt" --fields-csv "${d}/consumer-fields.csv" \
        >"${d}/consumer.log" 2>&1 &
    CON_PID=$!
    # shm-feeder の CPU（/proc。受け側が読んでいる間の 2 秒後から終わる 1 秒前まで）
    sleep 2
    f1=$(proc_ticks "$FEEDER_PID"); ta=$(now_s)
    sleep $(( csec - 3 ))
    f2=$(proc_ticks "$FEEDER_PID"); tb=$(now_s)
    FEED_CPU_PROC=$(awk -v a="$f1" -v b="$f2" -v hz="$CLK_TCK" -v w="$(t_diff "$ta" "$tb")" \
        'BEGIN { if (a == "" || b == "" || w <= 0) { print "?"; exit } printf "%.1f", (b - a) / hz / w * 100 }')
    wait "$CON_PID" 2>/dev/null; CON_PID=""
    wait "$FEEDER_PID" 2>/dev/null; FEED_RC=$?; FEEDER_PID=""
    echo "cpu.feeder_proc_pct=${FEED_CPU_PROC}" >"${d}/cpu.txt"
    say "  shm-feeder の終了コード ${FEED_RC}、受け側の開始 ${t0}（${d}）"
    return 0
}

declare -A RES
# 映像 1 系統の判定（受け側）。$1=consumer.txt $2=系統 $3=出力先。JV に結果
judge_ch() {
    local c="$1" k="$2" p="ch$2" fails=() m rate f
    rate=$(kv "$p.rate_fps" "$c"); f=$(kv "$p.fields" "$c")
    [ "$(kv "$p.present" "$c")" = 1 ] || fails+=("共有メモリを開けていない")
    num_ok "$f" "> 0" || fails+=("フィールドを読めていない")
    num_ok "$rate" ">= 59.94 * 0.999 && x <= 59.94 * 1.001" || fails+=("到着レート ${rate:-なし}/s（期待 59.940 ±0.1%）")
    [ "$(kv "$p.incomplete" "$c")" = 0 ] || fails+=("欠け $(kv "$p.incomplete" "$c")")
    [ "$(kv "$p.header_channel" "$c")" = "$k" ] || fails+=("ヘッダの系統番号 $(kv "$p.header_channel" "$c")")
    [ "$(kv "$p.tag_ok" "$c")" = "$f" ] || fails+=("画素の印を確認できたフィールド $(kv "$p.tag_ok" "$c")／${f}")
    for m in slot_channel_errors tag_channel_errors tag_channel_absent parity_errors rtp_backwards rtp_grid_errors \
        tag_line_errors tag_field_errors size_errors; do
        [ "$(kv "$p.$m" "$c")" = 0 ] || fails+=("${m} $(kv "$p.$m" "$c")")
    done
    [ "$(kv "$p.lines_min" "$c")" = 540 ] && [ "$(kv "$p.lines_max" "$c")" = 540 ] && [ "$(kv "$p.linesize" "$c")" = 4800 ] &&
        [ "$(kv "$p.data_size" "$c")" = 2592000 ] && [ "$(kv "$p.interlaced" "$c")" = 1 ] ||
        fails+=("形式 lines $(kv "$p.lines_min" "$c")〜$(kv "$p.lines_max" "$c")、linesize $(kv "$p.linesize" "$c")、data_size $(kv "$p.data_size" "$c")、interlaced $(kv "$p.interlaced" "$c")")
    [ ${#fails[@]} -eq 0 ] && JV=PASS || JV=FAIL
    {
        echo "  系統${k}: ${JV}  ${f:-?} 枚（第1 $(kv "$p.fields_first" "$c")／第2 $(kv "$p.fields_second" "$c")）、${rate:-?}/s、欠け $(kv "$p.incomplete" "$c")、ヘッダの系統番号 $(kv "$p.header_channel" "$c")、画素の系統番号 一致 $(kv "$p.tag_ok" "$c")／不一致 $(kv "$p.tag_channel_errors" "$c")、第1／第2の乱れ $(kv "$p.parity_errors" "$c")、rtp の逆行 $(kv "$p.rtp_backwards" "$c")、周期外れ $(kv "$p.rtp_grid_errors" "$c")"
        echo "          参考: 飛び $(kv "$p.rtp_skipped_fields" "$c")、通し番号の抜け $(kv "$p.tag_counter_gaps" "$c")、読んでいる間の上書き $(kv "$p.torn" "$c")、読めず $(kv "$p.seq_gaps" "$c")、新着なしの周期 $(kv "$p.repeat_ticks" "$c")／2 枚以上の周期 $(kv "$p.multi_ticks" "$c")、到着→取り出し 平均 $(kv "$p.pickup_ms_avg" "$c") ms／最大 $(kv "$p.pickup_ms_max" "$c") ms"
        for x in "${fails[@]}"; do echo "    FAIL: $x"; done
    } | tee -a "$3"
}

# --- 試験1: 30 秒の連続供給 ---------------------------------------------------------
hr
say "試験1: 映像 4 系統＋音声、受け側が ${FEEDER_RUN_S} 秒読む"
D1="${OUT}/feed"
if run_feed feed "$FEEDER_RUN_S"; then
    c="${D1}/consumer.txt"; f="${D1}/feeder.txt"; j="${D1}/judge.txt"; : >"$j"
    v_ok=1
    for k in 1 2 3 4; do judge_ch "$c" "$k" "$j"; [ "$JV" = PASS ] || v_ok=0; done
    RES[video]=$( [ "$v_ok" -eq 1 ] && echo PASS || echo FAIL )
    a_f=()
    ar=$(kv audio.rate_hz "$c"); p1=$(kv audio.peak_dbfs_ch1 "$c"); p2=$(kv audio.peak_dbfs_ch2 "$c")
    num_ok "$ar" ">= 48000 * 0.999 && x <= 48000 * 1.001" || a_f+=("サンプルレート ${ar:-なし} Hz（期待 48000 ±0.1%）")
    [ "$(kv audio.channels "$c")" = 2 ] || a_f+=("チャンネル数 $(kv audio.channels "$c")")
    [ "$(kv audio.sample_rate "$c")" = 48000 ] || a_f+=("sample_rate $(kv audio.sample_rate "$c")")
    num_ok "$p1" ">= -6.12 && x <= -5.92" || a_f+=("ch1 のピーク ${p1:-なし} dBFS（期待 −6.02 ±0.1）")
    num_ok "$p2" ">= -12.14 && x <= -11.94" || a_f+=("ch2 のピーク ${p2:-なし} dBFS（期待 −12.04 ±0.1）")
    [ "$(kv audio.rtp_gaps "$c")" = 0 ] || a_f+=("rtp の飛び $(kv audio.rtp_gaps "$c")")
    [ "$(kv audio.incomplete "$c")" = 0 ] || a_f+=("欠け $(kv audio.incomplete "$c")")
    RES[audio]=$( [ ${#a_f[@]} -eq 0 ] && echo PASS || echo FAIL )
    {
        echo "  音声: ${RES[audio]}  $(kv audio.blocks "$c") ブロック、${ar:-?} Hz、$(kv audio.channels "$c") ch、ピーク ch1 ${p1:-?} / ch2 ${p2:-?} dBFS、rtp の飛び $(kv audio.rtp_gaps "$c")、読めず $(kv audio.seq_gaps "$c")"
        for x in "${a_f[@]}"; do echo "    FAIL: $x"; done
    } | tee -a "$j"
    cpu_g=$(kv feeder.cpu_pct "$f"); cpu_p=$(kv cpu.feeder_proc_pct "${D1}/cpu.txt")
    if num_ok "$cpu_g" "< 100" && { [ "$cpu_p" = "?" ] || num_ok "$cpu_p" "< 100"; }; then RES[cpu]=PASS; else RES[cpu]=FAIL; fi
    {
        echo "  shm-feeder の CPU: ${RES[cpu]}  getrusage ${cpu_g:-?}%（全体 $(kv feeder.seconds "$f") 秒、user $(kv feeder.cpu_user_s "$f") s／system $(kv feeder.cpu_sys_s "$f") s）、/proc ${cpu_p:-?}%（受け側が読んでいる間）。1 CPU＝100%"
        echo "          1 周期の処理（4 系統の複写と印）: 平均 $(kv feeder.work_ms_avg "$f") ms／最大 $(kv feeder.work_ms_max "$f") ms、複写 $(kv feeder.copy_mb_per_s "$f") MB/s"
        echo "          起床の遅れ: 最大 $(kv feeder.wake_late_ms_max "$f") ms、2ms 超 $(kv feeder.wake_late_over_2ms "$f") 回、5ms 超 $(kv feeder.wake_late_over_5ms "$f") 回、飛ばした周期 $(kv feeder.skipped_ticks "$f")、音声で飛ばしたブロック $(kv feeder.audio.skipped_blocks "$f")"
        echo "          shm-feeder 自身の集計: 系統1〜4 $(kv feeder.ch1.rate_fps "$f")／$(kv feeder.ch2.rate_fps "$f")／$(kv feeder.ch3.rate_fps "$f")／$(kv feeder.ch4.rate_fps "$f") /s、音声 $(kv feeder.audio.rate_hz "$f") Hz"
    } | tee -a "$j"
else
    RES[video]=FAIL; RES[audio]=FAIL; RES[cpu]=FAIL
fi

# --- 試験2: 系統2 と音声を 6 秒で止める -------------------------------------------------
RES[stop]=未実施
if [ "$STOP_TEST" = "1" ]; then
    hr
    say "試験2: 系統2 と音声の書き込みを 6 秒で止める（受け側は 12 秒読む）"
    D2="${OUT}/stop"
    if run_feed stop 12 --stop 2@6 --stop a@6; then
        c="${D2}/consumer.txt"; f="${D2}/feeder.txt"; j="${D2}/judge.txt"; : >"$j"
        s_f=()
        se=$(kv ch2.stale_events "$c"); sd=$(kv ch2.stale_delay_ms_last "$c")
        ne=$(kv ch2.sig_nosignal_events "$c"); nd=$(kv ch2.sig_nosignal_delay_ms_last "$c")
        [ "$se" = 1 ] || s_f+=("系統2 の「保持不可」の判断が ${se:-0} 回（期待 1）")
        num_ok "$sd" ">= 200 && x <= 240" || s_f+=("系統2 の「保持不可」までの時間 ${sd:-なし} ms（期待 200〜240。受け側の周期 16.7ms を含む）")
        [ "$ne" = 1 ] || s_f+=("系統2 の受信状態「信号なし」が ${ne:-0} 回（期待 1）")
        num_ok "$nd" ">= 1000 && x <= 1100" || s_f+=("系統2 の「信号なし」までの時間 ${nd:-なし} ms（期待 1000〜1100）")
        for k in 1 3 4; do
            [ "$(kv "ch${k}.stale_events" "$c")" = 0 ] || s_f+=("系統${k} にも「保持不可」が $(kv "ch${k}.stale_events" "$c") 回")
            num_ok "$(kv "ch${k}.rate_fps" "$c")" ">= 59.94 * 0.999 && x <= 59.94 * 1.001" || s_f+=("系統${k} のレート $(kv "ch${k}.rate_fps" "$c")/s")
            [ "$(kv "ch${k}.sig_final" "$c")" = receiving ] || s_f+=("系統${k} の受信状態 $(kv "ch${k}.sig_final" "$c")（期待 receiving）")
        done
        [ "$(kv ch2.tile_final "$c")" = nosignal ] || s_f+=("系統2 の最後のタイル $(kv ch2.tile_final "$c")（期待 nosignal）")
        RES[stop]=$( [ ${#s_f[@]} -eq 0 ] && echo PASS || echo FAIL )
        {
            echo "  ${RES[stop]}  系統2: 止めた時刻 $(kv feeder.ch2.stopped_at_s "$f") 秒（shm-feeder の時計）、受け側の「保持不可」${se:-0} 回・最後の到着から ${sd:-?} ms、受信状態「信号なし」${ne:-0} 回・${nd:-?} ms、最後のタイル $(kv ch2.tile_final "$c")"
            echo "          他の系統: 系統1 $(kv ch1.rate_fps "$c")/s（保持不可 $(kv ch1.stale_events "$c")）、系統3 $(kv ch3.rate_fps "$c")/s（$(kv ch3.stale_events "$c")）、系統4 $(kv ch4.rate_fps "$c")/s（$(kv ch4.stale_events "$c")）"
            echo "          参考: 音声 止めた時刻 $(kv feeder.audio.stopped_at_s "$f") 秒、受け側の無音への切り替え $(kv audio.stale_events "$c") 回"
            for x in "${s_f[@]}"; do echo "    FAIL: $x"; done
        } | tee -a "$j"
    else
        RES[stop]=FAIL
    fi
fi

cleanup
hr
{
    say " 判定（shm-feeder の単体試験）"
    hr
    say "映像 4 系統（59.940/s、欠け 0、系統番号の一致、並びの乱れ 0、rtp の逆行 0）: ${RES[video]}"
    say "音声（48kHz・2ch、ピーク −6.02／−12.04 dBFS、rtp の飛び 0）              : ${RES[audio]}"
    say "shm-feeder の CPU（映像 4 系統＋音声で 1 CPU 未満）                       : ${RES[cpu]}"
    say "書き込みの停止（約 200ms で保持不可、約 1 秒で信号なし、他の系統は継続）  : ${RES[stop]}"
    hr
    [ -s "${D1}/judge.txt" ] && cat "${D1}/judge.txt"
    [ -s "${OUT}/stop/judge.txt" ] && { echo ""; cat "${OUT}/stop/judge.txt"; }
} | tee "${OUT}/report.txt"
say "保存先: ${OUT}"
FAILS=0
for x in "${RES[video]}" "${RES[audio]}" "${RES[cpu]}" "${RES[stop]}"; do [ "$x" = FAIL ] && FAILS=$((FAILS + 1)); done
[ "$FAILS" -eq 0 ] && exit 0 || exit 1
