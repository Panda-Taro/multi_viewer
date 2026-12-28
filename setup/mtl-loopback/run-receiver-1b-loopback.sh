#!/usr/bin/env bash
# =============================================================================
# run-receiver-1b-loopback.sh
#
# MultiViewer ステップ1b ― 受信部の 4 系統化と、合成部への受け渡し（共有メモリ）の検証
# MultiViewer ステップ1c ― MTL のスケジューラの分割の検証（SCENARIOS=S）
# MultiViewer ステップ1d ― 送信側を 2 スケジューラに分けて 4 系統 59.940/s を測る（SCENARIOS=T）
# MultiViewer ステップ1e ― 1080/59.94p の受信、受信中の素材の切り替え、重複と本数の拒否（SCENARIOS=U）
# （VM のループバック、検証専用）
#
# 実行方法（リポジトリの最上位で）:
#   sudo bash setup/mtl-loopback/run-receiver-1b-loopback.sh               （1b: P F B）
#   sudo SCENARIOS=S bash setup/mtl-loopback/run-receiver-1b-loopback.sh   （1c: S）
#   sudo SCENARIOS=T bash setup/mtl-loopback/run-receiver-1b-loopback.sh   （1d: T）
#   sudo SCENARIOS=U bash setup/mtl-loopback/run-receiver-1b-loopback.sh   （1e: U）
#
# 前提: setup/verify-environment.sh で MTL を /opt/multiviewer-verify/prefix に導入済みであること。
#       ステップ1a の検証（run-receiver-loopback.sh）と同じ仕組みで動く。
#
# このスクリプトがやること:
#   1) 前提の確認（root、導入済みの MTL、lo の状態、/dev/shm の空き。すべて読み取りのみ）
#   2) ビルド: 受信部（mv-receiver）、検証用の受け側（mv-ipc-consumer）、単体試験（test_sdp、
#      test_admit、test_ipc）、送信プログラム（mtl-st2110-tx）を /opt/multiviewer-verify/receiver-1b/ に作る
#   3) 単体試験（MTL 不要）: SDP の解釈、操作の受け付けの判定（重複、59.94p の本数）、共有メモリの取り決め（seqlock、epoch、状態の受け渡し）
#   4) 安全確認（--preflight）: Hyper-V の vdev_netvsc が SSH の NIC に触れないことを確かめる（付録F-4）
#   5) hugepages（2MiB）の一時確保（永続設定には書かない。終了時に元の値へ戻す）
#   6) 試験
#        P  段階的な性能確認: 映像 1 → 2 → 4 系統（＋音声 1 系統）。受信部・受け側・送信の CPU（プロセス
#           ごとと、スレッドごと）、MTL がセッションを載せたスケジューラ（lcore）、系統ごとのレート・欠け・
#           損失・複写の時間を記録し、何系統まで成立するかと、何で頭打ちになるかを残す
#        F  1 系統の送信だけを止める（既定: 系統2 を 8 秒で）。他の系統が受信を続けること（確認2）、
#           受け側が約 200ms で「保持不可」と判断すること（確認3、FR-CMP-12）、受信部の状態表示が
#           約 1 秒で「信号なし」になること（確認4、FR-GUI-11）を、同じ操作で見る
#        B  不正な SDP を混ぜて起動する（系統3＝RGB、系統4＝存在しないファイル）。系統1・2 と
#           音声は受信を始めること（確認5）
#        S  ステップ1c: 受信部の MTL のスケジューラを 1・2・4 個に分けて、映像 4 系統＋音声 1 系統を
#           受ける。構成ごとに 3 点を見る:
#             1. 4 系統とも 59.940 フィールド/秒（欠け 1% 以下、並びの乱れなし）
#             2. スケジューラが複数作られ、系統が分散している（受信部のログと summary）
#             3. どのスレッドも飽和していない（MTL 自身の負荷の指標 cpu busy が 95 以下＝MTL が
#                「忙しい」とみなす閾値（rx_video_session_is_cpu_busy）を超えない、カーネルのソケットが
#                パケットを捨てていない（/proc/net/udp の drops、/proc/net/snmp の RcvbufErrors）、
#                スケジューラ以外の受信部のスレッドと受け側が 90% 未満）
#           MTL のスケジューラはビジーポーリングで常に 100% 前後に見えるため（1b の 1 系統でも 101.5%）、
#           スレッドの CPU 使用率では飽和を判断できない。CPU 使用率は記録として残す。
#           送信プログラムも MTL を使い、同じ VM の CPU を取り合う。受信部の lcore（CPU 1〜s）と
#           送信の CPU（残りの CPU。--cpus）を分けて指定する。送信は lcore を使わずスレッドで動かす
#           （MTL のプロセス間の lcore 管理は lcore の番号で行うため、2 つのプロセスが lcore を明示すると
#           取り合いになる）。送信が 59.94/s を出せなかった構成は「判定できず」とする
#        T  ステップ1d: 送信を 2 つのスケジューラに分けて（帯域枠 1300）、映像 4 系統＋音声を 59.940/s で
#           送り、受信部を測る。見る 3 点は S と同じ（判定の基準も同じ）。構成は 4 vCPU に収まるもの:
#             t1（主）  受信部 スケジューラ 1 個（lcore 1、帯域枠は MTL の既定）／送信 2 個（CPU 2,3）
#             t2（参考）受信部 2 個（lcore 1-2、帯域枠 2600）／送信 2 個（CPU 0,3）。ビジーポーリングの
#                       スレッドが 4 本で 4 CPU をすべて使う
#           送信が 2 つのスケジューラに分かれたか（作業A の修正の確認）を tx.log から確かめる。
#           全体の CPU 使用率が 97% 以上、または steal が 2% 以上で成立しなかった構成は「測定不能」
#           （VM の CPU が足りず、受信部の性能を測れていない）。送信が 59.94/s を出せなかった構成は
#           「判定できず」。ステップ1c の 4 系統の頭打ちが送信側だった理由は、MTL が送信の 1080i の
#           帯域を 1 系統 647 Mbps と数えるため（受信は 1294）。帯域枠 2600 では送信は 1 つに収まる
#        U  ステップ1e: 1080/59.94p と、受信中の操作（要件定義書 v6.1）。どれも 4 vCPU に収まる構成で、
#           受信部のスケジューラは 1 個（lcore 1）、送信は CPU 2,3
#             u1  59.94p を 1 系統。59.94 枚/秒、1 枚 1080 ライン、欠け 0
#             u2  59.94p を 2 系統（同時に受信できる上限）。同上
#             u3  59.94i を 2 系統受信しながら、系統1 の素材を 3 回切り替える（送信は 3 本）。画素に書いた
#                 系統番号で新しい素材に替わったこと、系統2 が欠けないこと。指示から最初の 1 枚までの時間を
#                 記録し、目標の 1 秒（FR-SRC-18）と比べる（超えても FAIL にはしない）
#             u4  59.94p を 2 系統（送信は系統1 だけ）、59.94i を 1 系統（系統3）、Leave を 1 系統（系統4）。
#                 系統3 と系統4 に、重複・3 本目の 59.94p・対応範囲外の SDP を設定し、系統4 は有効に戻す
#                 操作もする。すべて拒否され、系統3 は欠けずに受信を続け、系統4 は Leave と元の割り当てを
#                 保ち、理由と時刻が状態 JSON（last_rejection）に残ること
#           59.94p 2 系統＋59.94i 2 系統は、VM では行わない（実機で行う）
#   7) 判定のまとめ（report.txt）。確認1（系統番号の一貫性）と確認6（第1／第2の交互、
#      rtp_timestamp の単調増加）は P の結果から判定する
#   メモリの記録（ステップ1c）: 実行中ずっと、1 秒ごとに hugepages と通常のメモリ（/proc/meminfo）、
#      受信部・送信・受け側の RSS と hugepages、/dev/shm の使用量を memory.csv に残し、
#      段階（フェーズ）ごとの要約を memory-summary.txt に出す（記録のみ）
#   hugepages の条件（NFR-DEP-12）: 最初と、確保の直前に判定し、満たさなければ何も変更せず中止する
#      （減らして続行しない）。カーネルが一部しか確保できなかった場合も、元に戻して中止する。
#      条件の値と判定は hugepages.sh にまとめている
#   環境の記録（ステップ1d、env.txt）: /dev/dri、vainfo、ffmpeg のエンコーダ（h264_vaapi・libx264・
#      h264_qsv）、CPU の scaling_governor。確認するだけで、導入も設定の変更もしない
#
# このスクリプトがやらないこと:
#   - ネットワーク設定の変更（ip・tc・netplan・ethtool・sysctl net.* を使わない）
#   - 再起動、既存サービスの停止・無効化、パッケージの導入・削除
#   - 永続設定の書き込み、/opt/multiviewer/ の作成、リポジトリへの書き込み
#   受信部は試験中だけ /dev/shm に mv-verify-video1〜4・mv-verify-audio（合計 約 84MB）を作り、
#   終了時に消す（--ipc-unlink）。単体試験は /dev/shm に mvtest-<pid>-* を作り、終了時に消す。
#   /dev/shm は tmpfs（メモリ上。再起動で消える）であり、永続設定ではない。
#
# VM では ST2022-7（2 ポート）の確認はしない（ステップ1a と同じ理由。実機で行う）。
#
# 環境変数（省略可）:
#   HUGEPAGES_2M   必要な 2MiB ページの空き（既定 1024 = 2GiB。減らして続行しない）
#   HP_PROFILE     hugepages の条件。real（既定。実機＝NFR-DEP-12）か vm（検証用 VM。明示したときだけ）
#                  条件の値と判定は hugepages.sh にまとめている。満たさなければ何も変更せず中止する
#   RUN_S          各試験で送信する秒数（既定 20。STOP_AT + 6 以上）
#   SETTLE_S       送信を止めてから受信部を止めるまでの秒数（既定 4）
#   STAGES         P で試す映像の系統数（既定 "1 2 4"）
#   SCENARIOS      実行する試験（既定 "P F B"）
#   FAULT_N        F で使う映像の系統数（既定 auto: P で成立した最大の系統数。2 未満なら 2。
#                  P を行わないときは 4。VM で P を省くときは FAULT_N=2 を指定する）
#   STOP_CH        F で止める系統（既定 2）
#   STOP_AT        F で止める時刻（送信開始からの秒。既定 8）
#   AUDIO_SDP_NAME 音声の SDP（既定 lb-audio-ptime1.sdp）
#   PREFLIGHT_ONLY 1 にすると、ビルド・単体試験・安全確認までで終了する（hugepages も MTL も触らない）
#   ステップ1c（S）:
#   SPLITS         S で試す受信部のスケジューラの数（既定 "1 2 4"。1・2・4 のみ。4 系統を 3 つに均等に
#                  分けることはできない）。1 は分割しない場合の基準（送信は分割する）
#   SPLIT_RUN_S    S で各構成を送信する秒数（既定 30。MTL の統計（10 秒ごと）を 2 回以上取るため）
#   PLANS          構成を直接指定する（既定は SPLITS と CPU の数から自動で決める）。空白で区切り、1 つを
#                  「名前:受信部の帯域枠:受信部の lcore:送信の CPU:送信の帯域枠」で書く（帯域枠 0＝MTL の既定）
#                  例 PLANS="s2:2600:1-2:4,5:1300 s4:1300:1-4:0,5:1300"
#                  送信の帯域枠は 1300 で 2 つに分かれる（1080i の送信は 1 系統 647 Mbps。ステップ1d）
#   ステップ1d（T）:
#   T_PLANS        T で試す構成（既定 "t1 t2"）。t1・t2・t2x の名前か、PLANS と同じ形式で書く。
#                    t1  = t1:0:1:2,3:1300      受信部 1 個、送信 2 個（主）
#                    t2  = t2:2600:1-2:0,3:1300 受信部 2 個、送信 2 個（参考。CPU が重ならない組み合わせ）
#                    t2x = t2x:2600:1-2:2,3:1300 依頼の表どおり（受信部の lcore 2 と送信の CPU 2 が重なる）
#                  最初の構成で T を判定し、2 つ目以降は参考とする
#   ステップ1e（U）:
#   U_CASES        U で行う試験（既定 "u1 u2 u3 u4"）
#   U_RUN_S        U の各試験で送信する秒数（既定 30。28 以上。u3・u4 は受信開始の 10〜20.5 秒後に操作する）
#
# ログの保存先: /opt/multiviewer-verify/logs/receiver-1b-<日時>（S を含むときは receiver-1c-<日時>、
#               T を含むときは receiver-1d-<日時>、U を含むときは receiver-1e-<日時>）
#
# 終了コード: 0=判定がすべて PASS / 1=FAIL、または「観測できず」「判定できず」「測定不能」あり / 3=準備失敗・安全確認で中止
#   性能（P）で 4 系統が成立しないことは FAIL に数えない（VM の性能の記録として残す）
#   S は、分割した構成（2・4）で 2 点目（スケジューラの分散）が成り立ち、かつ成立した構成（1・3 点目が
#   成り立ち、2 点目が成り立つか対象外）が 1 つ以上あれば PASS。送信が 59.94/s を出せなかった構成は「判定できず」
#   T は、最初の構成（既定 t1）が成立すれば PASS。あわせて、送信が 2 つのスケジューラに分かれたか（作業A）を判定する
#   U は、行った試験がすべて PASS であること。送信が 59.94/s を出せずに満たせなかったものは「判定できず」、
#   VM の CPU が尽きて満たせなかったものは「測定不能」
#   「観測できず」: 観測できる時間がなかった（例: 受け側が送信の停止より前に終わっていた）。FAIL とは
#   区別して理由とともに示す。各試験の実際の時刻は timeline.txt に残る
# =============================================================================
set -u
set -o pipefail

VERIFY_ROOT="/opt/multiviewer-verify"
PREFIX="${VERIFY_ROOT}/prefix"
WORK_DIR="${VERIFY_ROOT}/receiver-1b"
TS="$(date +%Y%m%d-%H%M%S)"
SCENARIOS="${SCENARIOS:-P F B}"
case " ${SCENARIOS} " in *" U "*) LOG_TAG="receiver-1e" ;; *" T "*) LOG_TAG="receiver-1d" ;; *" S "*) LOG_TAG="receiver-1c" ;; *) LOG_TAG="receiver-1b" ;; esac
OUT="${VERIFY_ROOT}/logs/${LOG_TAG}-${TS}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
RX_DIR="${REPO_DIR}/receiver"
SAMPLES="${RX_DIR}/tests/samples"
TX_SRC="${SCRIPT_DIR}/mtl-st2110-tx.c"
RX_BIN="${WORK_DIR}/mv-receiver"
CON_BIN="${WORK_DIR}/mv-ipc-consumer"
TEST_SDP_BIN="${WORK_DIR}/test_sdp"
TEST_IPC_BIN="${WORK_DIR}/test_ipc"
TEST_ADMIT_BIN="${WORK_DIR}/test_admit"
JUDGE_U="${SCRIPT_DIR}/judge-switch.py"
TX_BIN="${WORK_DIR}/mtl-st2110-tx"

# hugepages の判定・一時確保・復元（HUGEPAGES_2M・HP_PROFILE・HP_DIR・HP_NR もここで決まる）
# shellcheck source=hugepages.sh
. "${SCRIPT_DIR}/hugepages.sh" || exit 3
RUN_S="${RUN_S:-20}"
SETTLE_S="${SETTLE_S:-4}"
STAGES="${STAGES:-1 2 4}"
FAULT_N="${FAULT_N:-auto}"
STOP_CH="${STOP_CH:-2}"
STOP_AT="${STOP_AT:-8}"
AUDIO_SDP_NAME="${AUDIO_SDP_NAME:-lb-audio-ptime1.sdp}"
PREFLIGHT_ONLY="${PREFLIGHT_ONLY:-0}"
SPLITS="${SPLITS:-1 2 4}"
SPLIT_RUN_S="${SPLIT_RUN_S:-30}"
PLANS="${PLANS:-}"
T_PLANS="${T_PLANS:-t1 t2}"
U_CASES="${U_CASES:-u1 u2 u3 u4}"
U_RUN_S="${U_RUN_S:-30}"
# T で「測定不能」とする目安（成立しなかった構成について。CPU が足りずに受信部を測れていない）
T_SYS_FULL_PCT=97
T_STEAL_PCT=2
# MTL が「忙しい」とみなす cpu busy の閾値（lib/src/st2110/st_rx_video_session.h の
# rx_video_session_is_cpu_busy。cpu busy＝スケジューラの 1 周の平均時間 ÷（パケット間隔 × 3）× 100）
MTL_BUSY_LIMIT=95

IPC_PREFIX="mv-verify"
SHM_NAMES=("${IPC_PREFIX}-video1" "${IPC_PREFIX}-video2" "${IPC_PREFIX}-video3" "${IPC_PREFIX}-video4" "${IPC_PREFIX}-audio")
HOLD_MS=200

# 系統ごとの試験用 SDP（番号は固定。FR-VID-06）と A系の宛先ポート
declare -A VSDP VPORT
VSDP[1]="lb-video-bpm-refclk55.sdp";    VPORT[1]=20000
VSDP[2]="lb-video-gpm-refclk127.sdp";   VPORT[2]=20200
VSDP[3]="lb-video-ch3-bpm-refclk0.sdp"; VPORT[3]=20400
VSDP[4]="lb-video-ch4-gpm-refclk1.sdp"; VPORT[4]=20600
# 1080/59.94p の試験用 SDP（U）。3 本目は拒否を確かめるためだけに使い、送信しない
P1_SDP="lb-video-p1-1080p5994-bpm.sdp"; P1_PORT=20800
P2_SDP="lb-video-p2-1080p5994-gpm.sdp"
P3_SDP="lb-video-p3-1080p5994-gpm.sdp"
AUDIO_SDP="${SAMPLES}/${AUDIO_SDP_NAME}"

RX_PID=""
TX_PID=""
CON_PID=""
MEM_PID=""
MEM_T0=""

say() { printf '%s\n' "$*"; }
hr() { say "-----------------------------------------------------------------------------"; }
die() {
    say ""
    say "中止: $*"
    exit 3
}

shm_clean() {
    local n
    for n in "${SHM_NAMES[@]}"; do rm -f "/dev/shm/${n}"; done
}

# SIGTERM で止め、終了コードを返す。STOP_ELAPSED に止まるまでの秒数を入れる。
# $1=PID（timeout のもの）$2=待つ秒数。待っても止まらなければ、timeout と実際のプログラムの両方を
# SIGKILL で止める（timeout だけを止めると子が残るため）
STOP_ELAPSED=""
stop_pid() {
    local p="$1" i c ts
    STOP_ELAPSED=""
    [ -n "$p" ] || return 0
    ts=$(now_s)
    c=$(child_of "$p")
    kill -TERM "$p" 2>/dev/null
    for i in $(seq 1 $(( $2 * 5 ))); do
        kill -0 "$p" 2>/dev/null || break
        sleep 0.2
    done
    if kill -0 "$p" 2>/dev/null; then
        [ -n "$c" ] && kill -KILL "$c" 2>/dev/null
        kill -KILL "$p" 2>/dev/null
    fi
    wait "$p" 2>/dev/null
    local rc=$?
    STOP_ELAPSED=$(awk -v a="$ts" -v b="$(now_s)" 'BEGIN { printf "%.1f", b - a }')
    return "$rc"
}

# 残ったプロセスを止め、共有メモリを消し、hugepages を元の値へ戻す（EXIT で必ず呼ばれる）
cleanup() {
    stop_pid "$CON_PID" 5; CON_PID=""
    stop_pid "$TX_PID" 15; TX_PID=""
    stop_pid "$RX_PID" 30; RX_PID=""
    shm_clean
    hp_restore
    if [ -n "$MEM_PID" ]; then
        phase "後片付けの後（hugepages を戻した後）"
        mem_stop
    fi
}
meminfo_kb() { awk -v k="$1:" '$1 == k { print $2 }' /proc/meminfo; }
# key=value のファイルから値を読む。無ければ空
kv() { awk -v k="$1" 'index($0, k "=") == 1 { print substr($0, length(k) + 2); exit }' "$2" 2>/dev/null; }
# 数値の比較（awk）。例: num_ok "$x" ">= 10"
num_ok() { [ -n "$1" ] && awk -v x="$1" "BEGIN { exit !(x $2) }"; }
now_s() { date +%s.%N; }
# 時刻の計算は必ず printf で桁を指定して出す。awk の print は数値を OFMT（%.6g）で出すため、
# 1796541343.5 が 1.79654e+09 になり、時刻の比較が壊れる（1b の初回の検証で、待ちがすべて 0 秒に
# なった原因）
t_plus() { awk -v t="$1" -v a="$2" 'BEGIN { printf "%.6f\n", t + a }'; }
t_diff() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.3f\n", b - a }'; } # b − a（秒）
# 時刻 $1（now_s の値）まで待つ。すでに 0.5 秒以上過ぎていれば SLEEP_LATE に記録する
SLEEP_LATE=""
sleep_until() {
    local d
    d=$(awk -v t="$1" -v n="$(now_s)" 'BEGIN { printf "%.6f\n", t - n }')
    if awk -v d="$d" 'BEGIN { exit !(d > 0) }'; then
        sleep "$d"
    elif awk -v d="$d" 'BEGIN { exit !(d < -0.5) }'; then
        SLEEP_LATE="${SLEEP_LATE:+${SLEEP_LATE} }${d}"
    fi
}
# ファイルの更新時刻（now_s と同じ形式）。無ければ空
file_mtime() { [ -e "$1" ] && date -r "$1" +%s.%N 2>/dev/null; }
# プロセスの CPU 時間（全スレッドの user+system、clock tick）
proc_ticks() { [ -n "$1" ] && awk '{ printf "%.0f\n", $14 + $15 }' "/proc/$1/stat" 2>/dev/null || echo ""; }
# 全体の CPU（合計、idle+iowait、steal。clock tick）
sys_ticks() { awk '/^cpu / { t = 0; for (i = 2; i <= 9; i++) t += $i; printf "%.0f %.0f %.0f\n", t, $5 + $6, $9; exit }' /proc/stat; }
# スレッドごとの CPU 時間。1 行に「tid 名前 ticks 最後に動いた CPU 動いてよい CPU」
# （/proc/PID/task/TID/stat の 3 番目以降を、名前の括弧の後ろから数える。動いてよい CPU は
#   status の Cpus_allowed_list。MTL のスケジューラは 1 つの CPU に固定される）
thread_ticks() {
    local t
    [ -n "$1" ] || return 0
    for t in /proc/"$1"/task/*; do
        [ -r "$t/stat" ] || continue
        awk -v tid="${t##*/}" -v comm="$(tr ' ' '_' <"$t/comm" 2>/dev/null)" \
            -v allowed="$(awk '$1 == "Cpus_allowed_list:" { print $2 }' "$t/status" 2>/dev/null)" \
            '{ s = $0; sub(/^.*\) /, "", s); split(s, f, " "); printf "%s %s %.0f %s %s\n", tid, comm, f[12] + f[13], f[37], (allowed == "" ? "?" : allowed) }' \
            "$t/stat" 2>/dev/null
    done
}
# 2 回の thread_ticks の差から、スレッドごとの CPU 使用率（1 CPU＝100%）を多い順に出す
# $1=前 $2=後 $3=秒
thread_pct() {
    awk -v hz="$CLK_TCK" -v sec="$3" 'NR == FNR { a[$1] = $3; next }
        { d = $3 - (($1 in a) ? a[$1] : 0); printf "%7.1f%%  tid %-8s %-24s 最後に動いた CPU %-3s 動いてよい CPU %s\n", d / hz / sec * 100, $1, $2, $4, $5 }' \
        "$1" "$2" | sort -t% -k1,1nr
}
# プロセスのページフォルト（minflt majflt）
proc_faults() { [ -n "$1" ] && awk '{ printf "%.0f %.0f\n", $10, $12 }' "/proc/$1/stat" 2>/dev/null || echo ""; }
# メモリの逼迫の目安（/proc/vmstat の pgmajfault、allocstall_*（直接回収）の合計、compact_stall）
vm_snap() {
    awk '$1 == "pgmajfault" { m += $2 } $1 ~ /^allocstall/ { a += $2 } $1 == "compact_stall" { c += $2 }
        END { printf "%.0f %.0f %.0f\n", m, a, c }' /proc/vmstat 2>/dev/null
}
# 受信の途切れの分析（fields.csv と stats.jsonl）。複写の最大値や MTL の取り出し失敗が、いつ・どの系統で
# 起きたかを残す。全系統で同じ時刻に到着が途切れていれば、プロセス全体（または VM）が止まったことを示す
stall_analysis() { # $1=試験のディレクトリ
    local d="$1"
    echo "到着間隔（fields.csv。到着＝受信部の映像スレッドが MTL からフィールドを受け取った時刻）"
    awk -F, 'NR == 1 { next } { ch = $1; t = $NF + 0; if (t0 == "") t0 = t
        if (ch in last) { g = t - last[ch]
            if (g > mx[ch]) { mx[ch] = g; at[ch] = last[ch] - t0 }
            if (g > 50) { n50[ch]++; if (nl < 60) { nl++; list = list sprintf("  %9.3f 秒から %7.1f ms  系統%s\n", (last[ch] - t0) / 1000, g, ch) } } }
        last[ch] = t }
        END { for (c in mx) printf "  系統%s: 最大の間隔 %.1f ms（最初の到着から %.3f 秒の時点から）、50ms を超えた間隔 %d 回\n", c, mx[c], at[c] / 1000, n50[c]
              printf "50ms を超えた間隔（時刻順、最初の 60 件）:\n%s", list }' "${d}/fields.csv" 2>/dev/null
    echo ""
    echo "5 秒ごとの累積値（stats.jsonl。複写の最大値が跳ねた区間と、MTL の取り出し失敗が増えた区間を見る）"
    awk 'index($0, "\"type\":\"video\"") { t = ch = cm = sf = "?"
        if (match($0, /"t":[0-9.]+/)) t = substr($0, RSTART + 4, RLENGTH - 4)
        if (match($0, /"channel":[0-9]+/)) ch = substr($0, RSTART + 10, RLENGTH - 10)
        if (match($0, /"copy_ms_max":[0-9.]+/)) cm = substr($0, RSTART + 14, RLENGTH - 14)
        if (match($0, /"slot_get_frame_fail":[0-9]+/)) sf = substr($0, RSTART + 22, RLENGTH - 22)
        printf "  %8s 秒  系統%s  複写の最大 %s ms  MTL の取り出し失敗 %s\n", t, ch, cm, sf }' "${d}/stats.jsonl" 2>/dev/null
}
# timeout の子（実際のプログラム）の PID
child_of() { [ -n "$1" ] && pgrep -P "$1" 2>/dev/null | head -n 1; }

# --- メモリの記録（ステップ1c）------------------------------------------------------
# 1 秒ごとに /proc/meminfo、受信部・送信・受け側の /proc/PID/status、/dev/shm の使用量を memory.csv に
# 追記する。phase で今の段階を書き、その時点の値も 1 行残す（どの段階で何が増えたかを見るため）。
# 記録のみ。hugepages の条件の判定（NFR-DEP-12）は hugepages.sh で行う
MEM_HEADER="t_s,phase,MemTotal_kB,MemFree_kB,MemAvailable_kB,Cached_kB,Shmem_kB,AnonPages_kB,HugePages_Total,HugePages_Free,HugePages_Rsvd,Hugepagesize_kB,rx_VmRSS_kB,rx_RssAnon_kB,rx_RssShmem_kB,rx_HugetlbPages_kB,tx_VmRSS_kB,tx_RssAnon_kB,tx_RssShmem_kB,tx_HugetlbPages_kB,con_VmRSS_kB,con_RssShmem_kB,devshm_used_kB"
mem_sample() {
    local ph rx tx con
    ph=$(cat "${OUT}/.phase" 2>/dev/null)
    rx=$(pgrep -x mv-receiver 2>/dev/null | head -n 1)
    tx=$(pgrep -x mtl-st2110-tx 2>/dev/null | head -n 1)
    con=$(pgrep -x mv-ipc-consumer 2>/dev/null | head -n 1)
    awk -v t0="$MEM_T0" -v now="$(now_s)" -v ph="$ph" \
        -v shm="$(df -Pk /dev/shm 2>/dev/null | awk 'NR == 2 { print $3 }')" \
        -v rxf="${rx:+/proc/${rx}/status}" -v txf="${tx:+/proc/${tx}/status}" -v conf="${con:+/proc/${con}/status}" '
        function st(f, k,   line, a, v) {
            v = ""
            if (f == "") return ""
            while ((getline line < f) > 0) { split(line, a, /[ \t:]+/); if (a[1] == k) { v = a[2]; break } }
            close(f)
            return v
        }
        BEGIN {
            while ((getline line < "/proc/meminfo") > 0) { split(line, a, /[ \t:]+/); m[a[1]] = a[2] }
            close("/proc/meminfo")
            printf "%.1f,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s", now - t0, ph, m["MemTotal"], m["MemFree"], m["MemAvailable"],
                m["Cached"], m["Shmem"], m["AnonPages"], m["HugePages_Total"], m["HugePages_Free"], m["HugePages_Rsvd"],
                m["Hugepagesize"]
            printf ",%s,%s,%s,%s", st(rxf, "VmRSS"), st(rxf, "RssAnon"), st(rxf, "RssShmem"), st(rxf, "HugetlbPages")
            printf ",%s,%s,%s,%s", st(txf, "VmRSS"), st(txf, "RssAnon"), st(txf, "RssShmem"), st(txf, "HugetlbPages")
            printf ",%s,%s,%s\n", st(conf, "VmRSS"), st(conf, "RssShmem"), shm
        }' >>"${OUT}/memory.csv" 2>/dev/null
}
# 段階の名前（, を含めない）を書き、その時点の値を 1 行残す
phase() {
    [ -n "$MEM_T0" ] || return 0
    printf '%s\n' "${1//,/、}" >"${OUT}/.phase"
    mem_sample
}
mem_start() {
    MEM_T0=$(now_s)
    echo "$MEM_HEADER" >"${OUT}/memory.csv"
    phase "$1"
    ( trap - EXIT INT TERM; while :; do sleep 1; mem_sample; done ) &
    MEM_PID=$!
}
mem_stop() {
    [ -n "$MEM_PID" ] || return 0
    kill "$MEM_PID" 2>/dev/null
    wait "$MEM_PID" 2>/dev/null
    MEM_PID=""
}
# memory.csv の段階ごとの要約（MiB）。段階は現れた順
mem_summary() {
    awk -F, 'NR == 1 { next }
        function mib(x) { return (x == "") ? "-" : sprintf("%.0f", x / 1024) }
        {
            ph = $2; hs = ($12 == "" ? 2048 : $12)
            if (!(ph in seen)) { seen[ph] = 1; order[++n] = ph; t1[ph] = $1; a1[ph] = $5; f1[ph] = $10; mina[ph] = $5 + 0; maxu[ph] = 0 }
            t2[ph] = $1; a2[ph] = $5; f2[ph] = $10; tot[ph] = $9
            if ($5 + 0 < mina[ph]) mina[ph] = $5 + 0
            u = ($9 - $10) * hs; if (u > maxu[ph]) maxu[ph] = u
            if ($13 + 0 > rr[ph]) rr[ph] = $13 + 0; if ($16 + 0 > rh[ph]) rh[ph] = $16 + 0
            if ($17 + 0 > tr[ph]) tr[ph] = $17 + 0; if ($20 + 0 > th[ph]) th[ph] = $20 + 0
            if ($21 + 0 > cr[ph]) cr[ph] = $21 + 0
            if ($23 != "" && (!(ph in sh) || $23 + 0 > sh[ph])) sh[ph] = $23 + 0
            if (memtotal == "") { memtotal = $3; hsize = hs }
        }
        END {
            printf "MemTotal %s MiB、hugepage の大きさ %s kB。値は MiB（hugepages の「使用」＝確保 − 空き）\n", mib(memtotal), hsize
            printf "%-44s %7s %22s %10s %16s %16s %8s %10s\n", "段階", "秒", "MemAvailable 始→最小→終", "hp 確保", "hp 使用（最大）", "受信部 RSS/hp", "送信 RSS/hp", "受け側RSS"
            for (i = 1; i <= n; i++) { p = order[i]
                printf "%-44s %7.1f %8s→%6s→%6s %10s %16s %9s/%-6s %6s/%-6s %8s  /dev/shm %s\n", p, t2[p] - t1[p], mib(a1[p]), mib(mina[p]), mib(a2[p]),
                    mib(tot[p] * hsize), mib(maxu[p]), mib(rr[p]), mib(rh[p]), mib(tr[p]), mib(th[p]), mib(cr[p]), mib(sh[p]) }
        }' "$1"
}

# --- カーネルのソケットの記録（ステップ1c）---------------------------------------------
# MTL の kernel socket は 1 フローに 1 つの UDP ソケットを使い、スケジューラのタスクレットの中で recvfrom する。
# スケジューラが追いつかないと、ソケットの受信バッファがあふれてカーネルがパケットを捨てる（MTL のソースの
# 注記どおり、過負荷の痕跡は UdpRcvbufErrors とパケットの損失に出る）。
# 受信部のソケット（/proc/PID/fd の socket:[inode] と /proc/net/udp の inode を突き合わせる）ごとに
# 「宛先ポート rx_queue（バイト） drops」を 1 行ずつ出す。mawk には strtonum が無いため 16 進は自前で直す
udp_socks() { # $1=PID
    local inodes
    [ -n "$1" ] || return 0
    inodes=$(ls -l "/proc/$1/fd" 2>/dev/null | sed -n 's/.*socket:\[\([0-9]*\)\].*/\1/p' | tr '\n' ' ')
    [ -n "$inodes" ] || return 0
    awk -v inodes=" ${inodes} " '
        function hex(s,   i, v) { v = 0; s = toupper(s); for (i = 1; i <= length(s); i++) v = v * 16 + index("0123456789ABCDEF", substr(s, i, 1)) - 1; return v }
        FNR == 1 { next }
        index(inodes, " " $10 " ") { split($2, la, ":"); split($5, q, ":"); printf "%.0f %.0f %.0f\n", hex(la[2]), hex(q[2]), $13 }' \
        /proc/net/udp 2>/dev/null
}
# システム全体の UDP の統計（/proc/net/snmp）。「InErrors RcvbufErrors SndbufErrors InDatagrams」
udp_snmp() {
    awk '$1 == "Udp:" { if (!h) { for (i = 2; i <= NF; i++) nm[i] = $i; h = 1; next } for (i = 2; i <= NF; i++) v[nm[i]] = $i }
        END { printf "%.0f %.0f %.0f %.0f\n", v["InErrors"], v["RcvbufErrors"], v["SndbufErrors"], v["InDatagrams"] }' /proc/net/snmp 2>/dev/null
}

say "============================================================================="
say " 受信部の 4 系統化と合成部への受け渡しの検証（ステップ1b、検証専用）"
say "============================================================================="

# -----------------------------------------------------------------------------
# 1) 前提の確認（読み取りのみ）
# -----------------------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "root で実行してください（sudo bash $0）。hugepages の一時確保と、MTL の kernel socket に root 権限が要ります。"
[ -f "${RX_DIR}/Makefile" ] || die "受信部のソースが見つかりません: ${RX_DIR}"
[ -f "$TX_SRC" ] || die "送信プログラムのソースが見つかりません: ${TX_SRC}"
[ -d "$SAMPLES" ] || die "試験用 SDP が見つかりません: ${SAMPLES}"
for k in 1 2 3 4; do [ -f "${SAMPLES}/${VSDP[$k]}" ] || die "試験用 SDP がありません: ${SAMPLES}/${VSDP[$k]}"; done
[ -f "$AUDIO_SDP" ] || die "音声の SDP がありません: ${AUDIO_SDP}"
[ -d "$PREFIX" ] || die "${PREFIX} がありません。先に setup/verify-environment.sh を実行してください。"
for c in gcc make pkg-config timeout nice pgrep getconf; do
    command -v "$c" >/dev/null 2>&1 || die "${c} が見つかりません。"
done
# timeout の終了コード: 外から SIGTERM で止めると、timeout が受信部の終了コードの代わりに 124（時間切れ）を
# 返すことがある（1b の初回の検証、確認5）。--preserve-status が使えれば付けて、受信部自身の終了コードを残す。
# 判定は終了コードに頼らず、受信部が自分で書いた summary の receiver.result と、ログの「結果:」の行で行う
TIMEOUT_VER=$(timeout --version 2>/dev/null | head -n 1)
TO_KEEP=()
timeout --preserve-status 5 true >/dev/null 2>&1 && TO_KEEP=(--preserve-status)
[ -f "$HP_NR" ] || die "${HP_NR} がありません（2MiB の hugepages を使えないカーネル構成）。"
[ -d /dev/shm ] || die "/dev/shm がありません（共有メモリを置けない）。"
num_ok "$RUN_S" ">= ${STOP_AT} + 6" || die "RUN_S（${RUN_S}）は STOP_AT（${STOP_AT}）+ 6 以上にしてください。"
[[ "$U_RUN_S" =~ ^[0-9]+$ ]] && [ "$U_RUN_S" -ge 28 ] || die "U_RUN_S（${U_RUN_S}）は 28 以上の整数にしてください。"
[[ "$SPLIT_RUN_S" =~ ^[0-9]+$ ]] && [ "$SPLIT_RUN_S" -ge 15 ] || die "SPLIT_RUN_S（${SPLIT_RUN_S}）は 15 以上の整数にしてください（MTL の統計は 10 秒ごと）。"
case "$STOP_CH" in 1|2|3|4) ;; *) die "STOP_CH は 1〜4" ;; esac

# hugepages の条件（NFR-DEP-12）を、ビルドやファイルの作成より先に確かめる。満たさなければ何も変更せず
# 中止する。確保の直前にも、もう一度確かめる（PREFLIGHT_ONLY では確保しないので、最後に結果だけを出す）
if [ "$PREFLIGHT_ONLY" != "1" ]; then hp_require || exit 3; fi
# ここから先は後片付けが要る（中止した場合に他の実行の共有メモリへ触れないよう、判定の後で設定する）
trap cleanup EXIT
trap 'say ""; say "中断されました。"; exit 130' INT TERM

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
mem_start "開始（ビルドの前）"

LO_FLAGS=$(cat /sys/class/net/lo/flags 2>/dev/null || echo 0)
LO_UP=$(( LO_FLAGS & 1 ))
SHM_FREE_KB=$(df -Pk /dev/shm 2>/dev/null | awk 'NR == 2 { print $4 }')
CLK_TCK=$(getconf CLK_TCK 2>/dev/null || echo 100)
NCPU=$(nproc 2>/dev/null || echo 1)
HAVE_PY=0
command -v python3 >/dev/null 2>&1 && HAVE_PY=1

# --- 符号化の判断材料（ステップ1d。確認するだけ。導入も設定の変更もしない）---------------------
# 全文は別のファイルに残し、env.txt には 1 行ずつ要約を出す
DRI_LINE="無し（/dev/dri が無い。GPU が VM に渡されていない）"
if [ -d /dev/dri ]; then
    ls -l /dev/dri >"${OUT}/dev-dri.txt" 2>&1
    DRI_LINE="あり（$(awk 'NR > 1 && NF >= 9 { printf "%s%s %s %s:%s", s, $NF, $1, $3, $4; s = "、" }' "${OUT}/dev-dri.txt")）"
fi
if command -v vainfo >/dev/null 2>&1; then
    timeout 10 vainfo >"${OUT}/vainfo.txt" 2>&1
    VA_RC=$?
    VA_LINE="あり（$(command -v vainfo)、終了コード ${VA_RC}。$(grep -m1 -o 'Driver version: .*' "${OUT}/vainfo.txt" 2>/dev/null || grep -m1 -iE 'error|fail|cannot' "${OUT}/vainfo.txt" 2>/dev/null | cut -c1-120)。H.264 のエンコードのエントリポイント $(grep -cE 'VAProfileH264.*VAEntrypointEncSlice' "${OUT}/vainfo.txt" 2>/dev/null) 件、VideoProc $(grep -c 'VAEntrypointVideoProc' "${OUT}/vainfo.txt" 2>/dev/null) 件。全文 vainfo.txt）"
else
    VA_LINE="無し（vainfo が導入されていない。導入しない）"
fi
# ffmpeg のエンコーダ。$1=ffmpeg のパス $2=出力先
ff_enc() {
    timeout 20 "$1" -hide_banner -encoders >"$2" 2>&1
    printf 'h264_vaapi %s、libx264 %s、h264_qsv %s' \
        "$(grep -qw h264_vaapi "$2" && echo あり || echo なし)" "$(grep -qw libx264 "$2" && echo あり || echo なし)" \
        "$(grep -qw h264_qsv "$2" && echo あり || echo なし)"
}
FF_LINE=""
[ -x "${PREFIX}/bin/ffmpeg" ] && FF_LINE="検証用 ${PREFIX}/bin/ffmpeg: $(ff_enc "${PREFIX}/bin/ffmpeg" "${OUT}/ffmpeg-encoders-verify.txt")"
if command -v ffmpeg >/dev/null 2>&1 && [ "$(command -v ffmpeg)" != "${PREFIX}/bin/ffmpeg" ]; then
    FF_LINE+="${FF_LINE:+／}システム $(command -v ffmpeg): $(ff_enc "$(command -v ffmpeg)" "${OUT}/ffmpeg-encoders-system.txt")"
fi
[ -n "$FF_LINE" ] || FF_LINE="無し（ffmpeg が見つからない）"
GOV_F=/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor
GOV_LINE=$( [ -r "$GOV_F" ] && cat "$GOV_F" 2>/dev/null || echo "無し（${GOV_F} が無い。cpufreq が無い VM では通常）" )

{
    say "日時                : $(date '+%Y-%m-%d %H:%M:%S %z')"
    say "ホスト              : $(uname -n)  カーネル $(uname -r)"
    say "OS                  : $(. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-?}")"
    say "CPU                 : ${NCPU} 個（$(awk -F: '/model name/ { sub(/^ +/, "", $2); print $2; exit }' /proc/cpuinfo)）"
    say "メモリ              : MemTotal $(( $(meminfo_kb MemTotal) / 1024 )) MiB / MemAvailable $(( $(meminfo_kb MemAvailable) / 1024 )) MiB"
    say "gcc                 : $(gcc --version 2>/dev/null | head -n1)"
    say "MTL（pkg-config）   : ${MTL_VER}（libdir ${MTL_LIBDIR}）"
    say "ハイパーバイザ      : $(systemd-detect-virt 2>/dev/null || echo 不明)"
    say "lo                  : flags=${LO_FLAGS}（UP=${LO_UP}）"
    say "/dev/shm            : 空き $(( ${SHM_FREE_KB:-0} / 1024 )) MiB（受信部は約 84 MiB を使う）"
    say "hugepages（2MiB）   : nr=$(cat "$HP_NR") free=$(cat "${HP_DIR}/free_hugepages")（実行前）"
    say "python3             : $( [ "$HAVE_PY" -eq 1 ] && python3 --version 2>&1 || echo なし（状態 JSON の確認は grep で行う） )"
    say "timeout             : ${TIMEOUT_VER:-?}（--preserve-status: $( [ ${#TO_KEEP[@]} -gt 0 ] && echo 使う || echo 使えない )）"
    if command -v git >/dev/null 2>&1 && git -C "$REPO_DIR" rev-parse --short HEAD >/dev/null 2>&1; then
        say "リポジトリ          : $(git -C "$REPO_DIR" rev-parse --short HEAD)"
    fi
    say "設定                : RUN_S=${RUN_S} SETTLE_S=${SETTLE_S} STAGES=\"${STAGES}\" SCENARIOS=\"${SCENARIOS}\" FAULT_N=${FAULT_N} STOP_CH=${STOP_CH} STOP_AT=${STOP_AT}"
    say "                      HUGEPAGES_2M=${HUGEPAGES_2M} HP_PROFILE=${HP_PROFILE} AUDIO_SDP_NAME=${AUDIO_SDP_NAME}"
    say "系統と SDP          : 1=${VSDP[1]}（:${VPORT[1]}）2=${VSDP[2]}（:${VPORT[2]}）3=${VSDP[3]}（:${VPORT[3]}）4=${VSDP[4]}（:${VPORT[4]}）"
    say "共有メモリ          : /dev/shm/${IPC_PREFIX}-video1〜4、/dev/shm/${IPC_PREFIX}-audio（試験中のみ）"
    say "lcore               : P・F・B は指定しない（MTL を使う 2 つのプロセスの lcore は MTL の共有メモリの管理に任せる）"
    say "                      S は受信部に lcore（CPU 1〜s）、送信に CPU（--cpus。lcore を使わずスレッドで動かす）を指定"
    say "設定（S）           : SPLITS=\"${SPLITS}\" SPLIT_RUN_S=${SPLIT_RUN_S} PLANS=\"${PLANS}\""
    say "設定（T）           : T_PLANS=\"${T_PLANS}\"（測定不能の目安: 全体 ${T_SYS_FULL_PCT}% 以上、または steal ${T_STEAL_PCT}% 以上）"
    say "設定（U）           : U_CASES=\"${U_CASES}\" U_RUN_S=${U_RUN_S}"
    say "/dev/dri            : ${DRI_LINE}"
    say "vainfo              : ${VA_LINE}"
    say "ffmpeg エンコーダ   : ${FF_LINE}"
    say "scaling_governor    : ${GOV_LINE}"
} | tee "${OUT}/env.txt"

[ "$LO_UP" -eq 1 ] || die "lo が UP になっていません。本スクリプトはネットワーク設定を変更しないため、ここで止めます。"
[ "${SHM_FREE_KB:-0}" -ge 204800 ] || die "/dev/shm の空きが 200 MiB 未満です（$(( ${SHM_FREE_KB:-0} / 1024 )) MiB）。"
for n in "${SHM_NAMES[@]}"; do
    [ -e "/dev/shm/${n}" ] && say "注意: 前回の試験の共有メモリ /dev/shm/${n} が残っていたため消します（検証用の名前のみ）。"
done
shm_clean

# -----------------------------------------------------------------------------
# 2) ビルド
# -----------------------------------------------------------------------------
hr
phase "ビルド"
say "ビルド: ${WORK_DIR}"
MTL_FLAGS=$(pkg-config --cflags --libs mtl)
{
    echo "+ make -C ${RX_DIR} BUILD=${WORK_DIR} RPATH_FLAGS=... (test_sdp test_admit test_ipc mv-ipc-consumer mv-receiver)"
    make -C "$RX_DIR" BUILD="$WORK_DIR" RPATH_FLAGS="$RPATH_FLAGS" "$TEST_SDP_BIN" "$TEST_ADMIT_BIN" "$TEST_IPC_BIN" "$CON_BIN" "$RX_BIN" || exit 1
    echo "+ gcc -std=gnu11 -O2 -g -Wall -Wextra -I${RX_DIR}/src -o ${TX_BIN} ${TX_SRC} mv_sdp.c mv_netvsc_guard.c mv_sch_info.c ${MTL_FLAGS} -lpthread -lm ${RPATH_FLAGS}"
    # shellcheck disable=SC2086  # pkg-config の出力と RPATH_FLAGS は空白で区切って渡す
    gcc -std=gnu11 -O2 -g -Wall -Wextra -I"${RX_DIR}/src" -o "$TX_BIN" "$TX_SRC" \
        "${RX_DIR}/src/mv_sdp.c" "${RX_DIR}/src/mv_netvsc_guard.c" "${RX_DIR}/src/mv_sch_info.c" $MTL_FLAGS -lpthread -lm $RPATH_FLAGS
} >"${OUT}/build.log" 2>&1
BUILD_RC=$?
say "  コンパイラ警告: $(grep -c ': warning:' "${OUT}/build.log") 件（${OUT}/build.log）"
grep ': warning:' "${OUT}/build.log" | head -n 20 | sed 's/^/    /'
if [ "$BUILD_RC" -ne 0 ]; then
    tail -n 40 "${OUT}/build.log"
    die "ビルドに失敗しました（${OUT}/build.log）。"
fi

declare -A RESULT REASON
set_result() { RESULT[$1]=$2; REASON[$1]=$3; }

# -----------------------------------------------------------------------------
# 3) 単体試験（MTL を初期化しない）
# -----------------------------------------------------------------------------
hr
phase "単体試験と安全確認"
say "単体試験（MTL 不要）"
"$TEST_SDP_BIN" "$SAMPLES" >"${OUT}/test_sdp.txt" 2>&1
TEST_SDP_RC=$?
say "  SDP: $(tail -n 1 "${OUT}/test_sdp.txt")（${OUT}/test_sdp.txt）"
"$TEST_ADMIT_BIN" >"${OUT}/test_admit.txt" 2>&1
TEST_ADMIT_RC=$?
say "  操作の受け付け: $(tail -n 1 "${OUT}/test_admit.txt")（${OUT}/test_admit.txt）"
"$TEST_IPC_BIN" >"${OUT}/test_ipc.txt" 2>&1
TEST_IPC_RC=$?
say "  共有メモリ: $(tail -n 1 "${OUT}/test_ipc.txt")（${OUT}/test_ipc.txt）"
grep '^並行試験\|^NG' "${OUT}/test_ipc.txt" | sed 's/^/    /'
if [ "$TEST_SDP_RC" -eq 0 ] && [ "$TEST_ADMIT_RC" -eq 0 ] && [ "$TEST_IPC_RC" -eq 0 ]; then
    set_result UNIT PASS "test_sdp・test_admit・test_ipc とも合格"
else
    set_result UNIT FAIL "test_sdp の終了コード ${TEST_SDP_RC}、test_admit の終了コード ${TEST_ADMIT_RC}、test_ipc の終了コード ${TEST_IPC_RC}"
fi

# --check-sdp: 4 系統＋音声の SDP を一度に解釈し、系統の一覧に番号どおり出ることを確かめる
"$RX_BIN" --check-sdp --port-a kernel:lo --video1-sdp "${SAMPLES}/${VSDP[1]}" --video2-sdp "${SAMPLES}/${VSDP[2]}" \
    --video3-sdp "${SAMPLES}/${VSDP[3]}" --video4-sdp "${SAMPLES}/${VSDP[4]}" --audio-sdp "$AUDIO_SDP" \
    >"${OUT}/check-sdp-4ch.txt" 2>&1
CHK4_RC=$?
say "  4 系統＋音声の --check-sdp: 終了コード ${CHK4_RC}（0=すべて受理。${OUT}/check-sdp-4ch.txt）"
sed -n '/系統の一覧/,/^結果/p' "${OUT}/check-sdp-4ch.txt" | sed 's/^/    /'

# -----------------------------------------------------------------------------
# 4) 安全確認（読み取りのみ。MTL は初期化しない）
# -----------------------------------------------------------------------------
hr
"$RX_BIN" --video1-sdp "${SAMPLES}/${VSDP[1]}" --port-a kernel:lo --preflight >"${OUT}/preflight-receiver.txt" 2>&1
PF_RX=$?
"$TX_BIN" --video-sdp "1:${SAMPLES}/${VSDP[1]}" --port-a kernel:lo --preflight >"${OUT}/preflight-tx.txt" 2>&1
PF_TX=$?
sed -n '/安全確認/,$p' "${OUT}/preflight-receiver.txt"
[ "$PF_RX" -eq 0 ] && [ "$PF_TX" -eq 0 ] ||
    die "安全確認で中止しました（${OUT}/preflight-receiver.txt、preflight-tx.txt）。hugepages もネットワーク設定も変更していません。"

if [ "$PREFLIGHT_ONLY" = "1" ]; then
    hr
    say "（参考）本番の実行で hugepages を確保するときの判定（PREFLIGHT_ONLY では確保しない）:"
    hp_check
    hr
    say "PREFLIGHT_ONLY=1 のため、ここで終了します（hugepages も MTL も触っていません）。"
    say "単体試験: ${RESULT[UNIT]}  ${REASON[UNIT]}"
    say "保存先: ${OUT}"
    exit 0
fi

# -----------------------------------------------------------------------------
# 5) hugepages の一時確保（判定してから。満たさなければ確保せずに中止。足りていれば何もしない）
#    受信部と送信の 2 プロセスで使う
# -----------------------------------------------------------------------------
hr
phase "hugepages の確保"
hp_reserve "${OUT}/hugepages-orig.txt" >"${OUT}/hugepages-check.txt"
HP_RC=$?
cat "${OUT}/hugepages-check.txt"
[ "$HP_RC" -eq 0 ] || exit 3
phase "hugepages の確保後（試験の前）"

# -----------------------------------------------------------------------------
# 6) 試験
# -----------------------------------------------------------------------------
# 1 回の試験。RX_V[k]／TX_V[k] に系統 k の SDP（空なら使わない）を入れてから呼ぶ。
#   $1=名前 $2=--stop-video の値（空なら止めない）$3=受け側が読む系統（例 "1,2,3,4"）
# 受信部を起動 → 受け側を起動 → 送信を RUN_S 秒 → 受け側を送信終了の 2 秒前に止める →
# 送信終了 → SETTLE_S 秒待って受信部を止める。
#   受け側を送信終了の 2 秒前に止めるのは、送信の終了で全系統が止まることを「保持不可」と数えないため。
#   F（STOP_AT 秒で 1 系統を止める）では、受け側は止めた後も RUN_S − 2 − STOP_AT 秒（既定 10 秒）読み続ける
#   （RUN_S ≥ STOP_AT + 6 は起動時に確かめている）。
# 実際の時刻（送信開始を 0 とした秒）を timeline.txt に残し、判定では「観測できる時間があったか」を確かめる。
# CPU は送信開始の 3 秒後から受け側を止めるまでを測る（プロセスごと＝cpu.txt、スレッドごと＝cpu-threads.txt）。
declare -A RX_V TX_V
run_case() {
    local name="$1" stop="$2" con_ch="$3" d="${OUT}/$1" rargs=() targs=() k i
    mkdir -p "$d"
    CASE_RX_STARTED=0; CASE_TX_RC=""; CASE_RX_RC=""; CASE_RX_STOP_S=""
    CASE_REL_CAP=""; CASE_CAP_WRITTEN=""; CASE_REL_CON_END=""; CASE_TX_DELAY=""
    CPU_RX=""; CPU_TX=""; CPU_CON=""; CPU_SYS=""; CPU_STEAL=""; CPU_WIN=""
    SLEEP_LATE=""
    rargs=(--port-a kernel:lo --ipc-prefix "$IPC_PREFIX" --ipc-unlink --ipc-mode 0600
           --status-json "${d}/status.json" --status-interval-ms 500
           --stats-interval 5 --stats-json "${d}/stats.jsonl" --summary "${d}/summary.txt"
           --field-log "${d}/fields.csv" --audio-sdp "$AUDIO_SDP")
    targs=(--port-a kernel:lo --seconds "$RUN_S" --audio-sdp "$AUDIO_SDP")
    for k in 1 2 3 4; do
        [ -n "${RX_V[$k]:-}" ] && rargs+=("--video${k}-sdp" "${RX_V[$k]}")
        [ -n "${TX_V[$k]:-}" ] && targs+=(--video-sdp "${k}:${TX_V[$k]}")
    done
    [ -n "$stop" ] && targs+=(--stop-video "$stop")
    # ステップ1c（S）: スケジューラの帯域枠と lcore／CPU。run_split が local で渡す（P・F・B では空）
    [ -n "${CASE_RX_QUOTA:-}" ] && [ "$CASE_RX_QUOTA" != 0 ] && rargs+=(--data-quota-mbs-per-sch "$CASE_RX_QUOTA")
    [ -n "${CASE_RX_LCORES:-}" ] && rargs+=(--lcores "$CASE_RX_LCORES")
    [ -n "${CASE_TX_CPUS:-}" ] && targs+=(--cpus "$CASE_TX_CPUS")
    [ -n "${CASE_TX_QUOTA:-}" ] && [ "$CASE_TX_QUOTA" != 0 ] && targs+=(--data-quota-mbs-per-sch "$CASE_TX_QUOTA")
    # ステップ1e（U）: 受信部へ渡す追加の引数（受信中の操作の予定、系統の有効／無効）。run_u が local で渡す
    [ -n "${CASE_RX_EXTRA[*]:-}" ] && rargs+=("${CASE_RX_EXTRA[@]}")
    printf '%q ' "$RX_BIN" "${rargs[@]}" >"${d}/command-receiver.txt"
    printf '%q ' "$TX_BIN" "${targs[@]}" >"${d}/command-tx.txt"
    shm_clean
    phase "${name}: 受信部の起動"

    # 受信部は MTL の後片付けに時間がかかることがあるため、timeout の強制終了までの猶予を 25 秒にする
    # （stop_pid の待ち 30 秒より短く。止まるまでの秒数は記録する）
    (
        cd "$d" || exit 3
        exec timeout ${TO_KEEP[@]+"${TO_KEEP[@]}"} -k 25 $(( RUN_S + 300 )) nice -n 10 "$RX_BIN" "${rargs[@]}"
    ) >"${d}/receiver.log" 2>&1 &
    RX_PID=$!
    for i in $(seq 1 90); do
        grep -q '受信を開始' "${d}/receiver.log" 2>/dev/null && break
        kill -0 "$RX_PID" 2>/dev/null || break
        sleep 1
    done
    if ! grep -q '受信を開始' "${d}/receiver.log" 2>/dev/null; then
        say "  受信部が起動しませんでした。受信部のログ（末尾 30 行）:"
        tail -n 30 "${d}/receiver.log" | sed 's/^/    /'
        stop_pid "$RX_PID" 30; CASE_RX_RC=$?; CASE_RX_STOP_S=$STOP_ELAPSED; RX_PID=""
        return
    fi
    CASE_RX_STARTED=1
    local rx_t0
    rx_t0=$(now_s)   # 受信部の「受信を開始」から 1 秒以内の時刻
    say "  受信部を起動しました（${i} 秒）。共有メモリ: $(ls /dev/shm 2>/dev/null | grep -c "^${IPC_PREFIX}-") 個"
    ls -l /dev/shm/"${IPC_PREFIX}"-* >"${d}/shm-objects.txt" 2>&1

    (
        cd "$d" || exit 3
        exec timeout -k 5 $(( RUN_S + 200 )) nice -n 10 "$CON_BIN" --prefix "$IPC_PREFIX" --channels "$con_ch" \
            --hold-ms "$HOLD_MS" --wait 10 --summary "${d}/consumer.txt" --events "${d}/consumer-events.txt" \
            --fields-csv "${d}/consumer-fields.csv"
    ) >"${d}/consumer.log" 2>&1 &
    CON_PID=$!

    (
        cd "$d" || exit 3
        exec timeout -k 10 $(( RUN_S + 120 )) nice -n 10 "$TX_BIN" "${targs[@]}"
    ) >"${d}/tx.log" 2>&1 &
    TX_PID=$!
    for i in $(seq 1 300); do
        grep -q '送信を開始しました' "${d}/tx.log" 2>/dev/null && break
        kill -0 "$TX_PID" 2>/dev/null || break
        sleep 0.2
    done
    local t0 tw
    t0=$(now_s)
    if ! grep -q '送信を開始しました' "${d}/tx.log" 2>/dev/null; then
        say "  送信プログラムが送信を始めませんでした。送信のログ（末尾 20 行）:"
        tail -n 20 "${d}/tx.log" | sed 's/^/    /'
    else
        phase "${name}: 送信中"
        CASE_TX_DELAY=$(t_diff "$rx_t0" "$t0")
        if [ "${CASE_HISTORY:-0}" = 1 ]; then
            # 状態 JSON の履歴（0.25 秒ごと。送信が終われば止まる）。拒否の記録を 1 件ずつ確かめるため
            (
                while kill -0 "$TX_PID" 2>/dev/null; do
                    cat "${d}/status.json" 2>/dev/null
                    sleep 0.25
                done
            ) >"${d}/status-history.jsonl" &
        fi
        say "  送信を開始しました（${RUN_S} 秒$( [ -n "$stop" ] && echo "、系統 ${stop%@*} は ${stop#*@} 秒で停止" )）。"
        # CPU の計測（送信開始の 3 秒後から）
        sleep_until "$(t_plus "$t0" 3)"
        local prx ptx pcon s1 s2 r1 x1 c1 r2 x2 c2 ta tb
        prx=$(child_of "$RX_PID"); ptx=$(child_of "$TX_PID"); pcon=$(child_of "$CON_PID")
        thread_ticks "$prx" >"${d}/.thr-rx-1"; thread_ticks "$ptx" >"${d}/.thr-tx-1"
        local pf1 pf2 vm1 vm2 u1 u2
        pf1=$(proc_faults "$prx"); vm1=$(vm_snap)
        udp_socks "$prx" >"${d}/.udp-1"; u1=$(udp_snmp)
        r1=$(proc_ticks "$prx"); x1=$(proc_ticks "$ptx"); c1=$(proc_ticks "$pcon"); s1=$(sys_ticks); ta=$(now_s)
        if [ -n "$stop" ]; then
            # 止めた 2.5 秒後の状態 JSON。cp -p で、受信部が書いた時刻（mtime）を残す
            sleep_until "$(t_plus "$t0" "$(awk -v a="${stop#*@}" 'BEGIN { printf "%.3f", a + 2.5 }')")"
            cp -p "${d}/status.json" "${d}/status-after-stop.json" 2>/dev/null
            CASE_REL_CAP=$(t_diff "$t0" "$(now_s)")
            tw=$(file_mtime "${d}/status-after-stop.json")
            [ -n "$tw" ] && CASE_CAP_WRITTEN=$(t_diff "$t0" "$tw")
        fi
        sleep_until "$(t_plus "$t0" $(( RUN_S - 2 )))"
        r2=$(proc_ticks "$prx"); x2=$(proc_ticks "$ptx"); c2=$(proc_ticks "$pcon"); s2=$(sys_ticks); tb=$(now_s)
        thread_ticks "$prx" >"${d}/.thr-rx-2"; thread_ticks "$ptx" >"${d}/.thr-tx-2"
        pf2=$(proc_faults "$prx"); vm2=$(vm_snap)
        udp_socks "$prx" >"${d}/.udp-2"; u2=$(udp_snmp)
        cp -p "${d}/status.json" "${d}/status-running.json" 2>/dev/null
        CPU_WIN=$(t_diff "$ta" "$tb")
        pct() { [ -n "$1" ] && [ -n "$2" ] && awk -v a="$1" -v b="$2" -v hz="$CLK_TCK" -v w="$CPU_WIN" \
                'BEGIN { if (w <= 0) { print "?"; exit } printf "%.0f", (b - a) / hz / w * 100 }'; }
        CPU_RX=$(pct "$r1" "$r2"); CPU_TX=$(pct "$x1" "$x2"); CPU_CON=$(pct "$c1" "$c2")
        read -r CPU_SYS CPU_STEAL < <(awk -v a="$s1" -v b="$s2" 'BEGIN { split(a, p, " "); split(b, q, " ");
            t = q[1] - p[1]; if (t <= 0) { print "? ?"; exit } printf "%.0f %.1f\n", (t - (q[2] - p[2])) / t * 100, (q[3] - p[3]) / t * 100 }')
        {
            echo "window_s=${CPU_WIN}"
            echo "cpu.receiver_pct=${CPU_RX}"
            echo "cpu.tx_pct=${CPU_TX}"
            echo "cpu.consumer_pct=${CPU_CON}"
            echo "cpu.system_busy_pct=${CPU_SYS}"
            echo "cpu.steal_pct=${CPU_STEAL}"
            echo "cpu.count=${NCPU}"
            # 計測時間中の差分。複写の最大値が大きいとき、ページフォルトやメモリの回収で止まったかを見る
            awk -v a="$pf1" -v b="$pf2" 'BEGIN { split(a, p, " "); split(b, q, " ")
                printf "receiver.minflt_delta=%s\nreceiver.majflt_delta=%s\n", (a == "" || b == "") ? "?" : q[1] - p[1], (a == "" || b == "") ? "?" : q[2] - p[2] }'
            awk -v a="$vm1" -v b="$vm2" 'BEGIN { split(a, p, " "); split(b, q, " ")
                printf "vm.pgmajfault_delta=%s\nvm.allocstall_delta=%s\nvm.compact_stall_delta=%s\n", q[1] - p[1], q[2] - p[2], q[3] - p[3] }'
        } >"${d}/cpu.txt"
        # スレッドごと。MTL のスケジューラ（lcore に固定されたスレッド）は既定でビジーポーリングするため、
        # 負荷が低くても 100% 近くに見える。頭打ちの判断は、レートの不足とあわせて読むこと
        {
            echo "受信部（PID ${prx:-?}）のスレッドごとの CPU（1 CPU＝100%、${CPU_WIN} 秒間）:"
            thread_pct "${d}/.thr-rx-1" "${d}/.thr-rx-2" "$CPU_WIN"
            echo ""
            echo "送信（PID ${ptx:-?}）のスレッドごとの CPU:"
            thread_pct "${d}/.thr-tx-1" "${d}/.thr-tx-2" "$CPU_WIN"
        } >"${d}/cpu-threads.txt"
        # カーネルのソケットが捨てたパケット（計測時間中の差分）。受信部のソケットの drops と、システム全体の
        # UDP の統計。スケジューラが追いつかなければ、ここに数が出る（ステップ1c の 3 点目）
        {
            echo "window_s=${CPU_WIN}"
            echo "udp.rx_sockets=$(wc -l <"${d}/.udp-2" | tr -d ' ')"
            awk 'NR == FNR { a[$1] = $3; next } { d = $3 - (($1 in a) ? a[$1] : 0); s += d; t += $3 }
                END { printf "udp.rx_drops_delta=%.0f\nudp.rx_drops_total=%.0f\n", s, t }' "${d}/.udp-1" "${d}/.udp-2"
            awk -v a="$u1" -v b="$u2" 'BEGIN { split(a, p, " "); split(b, q, " ")
                printf "udp.snmp.InErrors_delta=%.0f\nudp.snmp.RcvbufErrors_delta=%.0f\nudp.snmp.SndbufErrors_delta=%.0f\nudp.snmp.InDatagrams_delta=%.0f\n", q[1] - p[1], q[2] - p[2], q[3] - p[3], q[4] - p[4] }'
            awk 'NR == FNR { a[$1] = $3; next } { printf "udp.port%s=rx_queue %s バイト、drops %s（計測時間中 +%.0f）\n", $1, $2, $3, $3 - (($1 in a) ? a[$1] : 0) }' \
                "${d}/.udp-1" "${d}/.udp-2"
        } >"${d}/udp.txt"
        rm -f "${d}"/.thr-rx-1 "${d}"/.thr-rx-2 "${d}"/.thr-tx-1 "${d}"/.thr-tx-2 "${d}"/.udp-1 "${d}"/.udp-2
        num_ok "$CPU_WIN" ">= 5" || say "  注意: CPU の計測時間が ${CPU_WIN} 秒しかありません（値は参考にならない）。"
    fi
    stop_pid "$CON_PID" 5; CON_PID=""
    CASE_REL_CON_END=$(t_diff "$t0" "$(now_s)")
    wait "$TX_PID" 2>/dev/null
    CASE_TX_RC=$?
    TX_PID=""
    phase "${name}: 送信の終了後"
    say "  送信の終了コード: ${CASE_TX_RC}（$(grep -E '^tx\.video[0-9]\.fields=|^tx\.audio\.frames=' "${d}/tx.log" | tr '\n' ' ')）"
    sleep "$SETTLE_S"
    stop_pid "$RX_PID" 30
    CASE_RX_RC=$?
    CASE_RX_STOP_S=$STOP_ELAPSED
    RX_PID=""
    phase "${name}: 受信部の停止後"
    {
        echo "t0_epoch=${t0}（送信プログラムの「送信を開始しました」を確認した時刻。以下は t0 からの秒）"
        [ -n "$stop" ] && echo "stop_video_at=${stop#*@}（系統 ${stop%@*}。送信側の時計で、送信開始から）"
        [ -n "$stop" ] && echo "status_after_stop_copied_at=${CASE_REL_CAP:-?}"
        [ -n "$stop" ] && echo "status_after_stop_written_at=${CASE_CAP_WRITTEN:-?}（受信部がその内容を書いた時刻）"
        echo "receiver_started_before_tx_s=${CASE_TX_DELAY:-?}（受信部の予定（--switch-at 等）は受信開始からの秒）"
        echo "cpu_window_s=${CPU_WIN:-?}"
        echo "consumer_stopped_at=${CASE_REL_CON_END}"
        echo "receiver_stop_s=${CASE_RX_STOP_S}（SIGTERM から終了まで）"
        echo "receiver_exit_code=${CASE_RX_RC}（timeout ${TO_KEEP[*]:-（--preserve-status なし）}）"
        echo "late_sleeps=${SLEEP_LATE:-なし}"
    } >"${d}/timeline.txt"
    stall_analysis "$d" >"${d}/stall-analysis.txt"
    # MTL がセッションをどのスケジューラ（lcore）に載せたか（MTL のログ。info 以上で出る）。ステップ1c で、
    # スケジューラの作成（sch_request）、帯域枠の加算、タスクレットの登録、lcore の取得と起動、lcore の指定、
    # 受信部・送信プログラム自身の配置の報告も残す
    local sch_re='sch_request|succ on sch|st30_rx_create\(|st30_tx_create\(|mt_sch_add_quota|mt_sch_get_by_socket|registered into slot|sch_start|succ on (shm|manager) lcore|SCH\(|lcores: |MTL のスケジューラ|送信のスケジューラ|送信側の MTL のスケジューラ|  sch [0-9]+: スレッド|^CPU: |^lcore: '
    grep -E "$sch_re" "${d}/receiver.log" >"${d}/mtl-sch-receiver.txt" 2>/dev/null
    grep -E "$sch_re" "${d}/tx.log" >"${d}/mtl-sch-tx.txt" 2>/dev/null
    # MTL のセッションの統計（10 秒ごと）。fps と cpu busy（MTL 自身の負荷の指標）
    grep -E 'RX_VIDEO_SESSION\(|RX_AUDIO_SESSION\(' "${d}/receiver.log" >"${d}/mtl-stat-receiver.txt" 2>/dev/null
    grep -E 'TX_VIDEO_SESSION\(|TX_AUDIO_SESSION\(' "${d}/tx.log" >"${d}/mtl-stat-tx.txt" 2>/dev/null
    say "  受信部の終了コード: ${CASE_RX_RC}（停止に ${CASE_RX_STOP_S} 秒）  CPU（1 CPU＝100%、${NCPU} CPU、${CPU_WIN:-?} 秒間）: 受信部 ${CPU_RX:-?}% 送信 ${CPU_TX:-?}% 受け側 ${CPU_CON:-?}% 全体の使用率 ${CPU_SYS:-?}% steal ${CPU_STEAL:-?}%"
    [ -n "$SLEEP_LATE" ] && say "  注意: 予定の時刻を過ぎてから処理した箇所があります（遅れ ${SLEEP_LATE} 秒。${d}/timeline.txt）"
    say "  hugepages（2MiB）: free=$(cat "${HP_DIR}/free_hugepages")（試験後）、残った共有メモリ $(ls /dev/shm 2>/dev/null | grep -c "^${IPC_PREFIX}-") 個"
}

# MTL のスケジューラへの映像のセッションの割り当て（"st20_rx_create_with_mask, succ on sch N" の数を sch
# ごとに）。無ければ空。終了時の "st20_rx_free, succ on sch N" は数えない
sch_summary() {
    grep -oE 'create_with_mask, succ on sch [0-9]+' "$1" 2>/dev/null | awk '{ n[$NF]++ } END { for (s in n) printf "sch%s に %d 個 ", s, n[s] }'
}

# 受信部側（summary.txt）の映像 1 系統。$1=summary $2=系統 $3=送った秒数 $4=出力先
# 1 枚のライン数と大きさは 1080/59.94i のフィールドが既定。1080/59.94p は JF_LINES・JF_SIZE で渡す
judge_rx_video() {
    local jl="${JF_LINES:-540}" jz="${JF_SIZE:-2592000}"
    local s="$1" k="$2" secs="$3" p="video$2" fails=() exp fields rate inc
    exp=$(kv "$p.expected_rate" "$s"); fields=$(kv "$p.fields" "$s"); rate=$(kv "$p.rate_fps" "$s"); inc=$(kv "$p.incomplete" "$s")
    [ "$(kv "$p.config_state" "$s")" = active ] || fails+=("系統の状態 $(kv "$p.config_state" "$s")（期待 active）")
    num_ok "$fields" ">= ${secs} * ${exp:-0} * 0.8" || fails+=("フィールド数 ${fields:-なし}（期待 ${secs} 秒 × ${exp:-?} の 8 割以上）")
    num_ok "$rate" ">= ${exp:-0} * 0.98 && x <= ${exp:-0} * 1.02" || fails+=("受信レート ${rate:-なし}/s（期待 ${exp:-?} ±2%）")
    num_ok "$inc" "<= ${fields:-0} * 0.01" || fails+=("欠けたフィールド ${inc:-?} 件（1% 超）")
    [ "$(kv "$p.field_lines_min" "$s")" = "$jl" ] && [ "$(kv "$p.field_lines_max" "$s")" = "$jl" ] ||
        fails+=("フィールドのライン数 $(kv "$p.field_lines_min" "$s")〜$(kv "$p.field_lines_max" "$s")（期待 ${jl}）")
    [ "$(kv "$p.data_size" "$s")" = "$jz" ] && [ "$(kv "$p.linesize" "$s")" = 4800 ] ||
        fails+=("data_size $(kv "$p.data_size" "$s")／linesize $(kv "$p.linesize" "$s")（期待 ${jz}／4800）")
    [ "$(kv "$p.parity_errors" "$s")" = 0 ] || fails+=("第1／第2の並びの乱れ $(kv "$p.parity_errors" "$s") 件")
    [ "$(kv "$p.rtp_grid_errors" "$s")" = 0 ] || fails+=("rtp_timestamp の周期外れ $(kv "$p.rtp_grid_errors" "$s") 件")
    [ "$(kv "$p.ipc.oversize" "$s")" = 0 ] || fails+=("共有メモリに入らなかったフィールド $(kv "$p.ipc.oversize" "$s") 件")
    [ ${#fails[@]} -eq 0 ] && JR=PASS || JR=FAIL
    {
        echo "  受信部 系統${k}: ${JR}  フィールド ${fields:-?}（第1 $(kv "$p.fields_first" "$s")／第2 $(kv "$p.fields_second" "$s")）、${rate:-?}/s、欠け ${inc:-?}、パケット損失 $(kv "$p.mtl.a.lost" "$s")、MTL の取り出し失敗 $(kv "$p.mtl.slot_get_frame_fail" "$s")、並びの乱れ $(kv "$p.parity_errors" "$s")、周期外れ $(kv "$p.rtp_grid_errors" "$s")、飛び $(kv "$p.rtp_skipped_fields" "$s")、共有メモリへ $(kv "$p.ipc.published" "$s") 枚（複写 平均 $(kv "$p.ipc.copy_ms_avg" "$s") ms／最大 $(kv "$p.ipc.copy_ms_max" "$s") ms）"
        for x in "${fails[@]}"; do echo "    FAIL: $x"; done
    } | tee -a "$4"
}

# 受け側（consumer.txt）の映像 1 系統。$1=consumer.txt $2=系統 $3=期待レート $4=出力先
# JC_CH（系統番号の一貫性）、JC_SEQ（確認6）、JC（全体）を返す
judge_con_video() {
    local c="$1" k="$2" exp="$3" p="ch$2" fails=() chf=() seqf=() rate m
    [ "$(kv "$p.present" "$c")" = 1 ] || fails+=("共有メモリを開けていない")
    [ "$(kv "$p.header_channel" "$c")" = "$k" ] || chf+=("共有メモリのヘッダの系統番号 $(kv "$p.header_channel" "$c")（期待 ${k}）")
    num_ok "$(kv "$p.fields" "$c")" "> 0" || fails+=("フィールドを 1 枚も読めていない")
    num_ok "$(kv "$p.tag_ok" "$c")" "> 0" || chf+=("送信側が画素に書いた系統番号を確認できたフィールドが無い")
    for m in slot_channel_errors tag_channel_errors tag_channel_absent; do
        [ "$(kv "$p.$m" "$c")" = 0 ] || chf+=("${m} $(kv "$p.$m" "$c")")
    done
    for m in parity_errors rtp_backwards rtp_grid_errors; do
        [ "$(kv "$p.$m" "$c")" = 0 ] || seqf+=("${m} $(kv "$p.$m" "$c")")
    done
    for m in tag_line_errors tag_field_errors size_errors; do
        [ "$(kv "$p.$m" "$c")" = 0 ] || fails+=("${m} $(kv "$p.$m" "$c")")
    done
    rate=$(kv "$p.rate_fps" "$c")
    num_ok "$rate" ">= ${exp:-0} * 0.98 && x <= ${exp:-0} * 1.02" || fails+=("受け側で見た到着レート ${rate:-なし}/s（期待 ${exp:-?} ±2%）")
    [ ${#chf[@]} -eq 0 ] && JC_CH=PASS || JC_CH=FAIL
    [ ${#seqf[@]} -eq 0 ] && num_ok "$(kv "$p.fields" "$c")" "> 0" && JC_SEQ=PASS || JC_SEQ=FAIL
    [ ${#fails[@]} -eq 0 ] && [ "$JC_CH" = PASS ] && [ "$JC_SEQ" = PASS ] && JC=PASS || JC=FAIL
    {
        echo "  受け側 系統${k}: ${JC}  読んだ $(kv "$p.fields" "$c") 枚（第1 $(kv "$p.fields_first" "$c")／第2 $(kv "$p.fields_second" "$c")）、到着 ${rate:-?}/s、ヘッダの系統番号 $(kv "$p.header_channel" "$c")、画素の系統番号 一致 $(kv "$p.tag_ok" "$c")／不一致 $(kv "$p.tag_channel_errors" "$c")、第1／第2の乱れ $(kv "$p.parity_errors" "$c")、rtp の逆行 $(kv "$p.rtp_backwards" "$c")、周期外れ $(kv "$p.rtp_grid_errors" "$c")、飛び $(kv "$p.rtp_skipped_fields" "$c")"
        echo "                   送信から抜けた通し番号 $(kv "$p.tag_counter_gaps" "$c")、読んでいる間の上書き $(kv "$p.torn" "$c")、取り出しが間に合わず読めず $(kv "$p.seq_gaps" "$c")、新着なしの周期 $(kv "$p.repeat_ticks" "$c")／2 枚以上の周期 $(kv "$p.multi_ticks" "$c")、到着→取り出し 平均 $(kv "$p.pickup_ms_avg" "$c") ms／最大 $(kv "$p.pickup_ms_max" "$c") ms、タイル（最後）$(kv "$p.tile_final" "$c")"
        for x in "${chf[@]}" "${seqf[@]}" "${fails[@]}"; do echo "    FAIL: $x"; done
    } | tee -a "$4"
}

# 音声（受信部と受け側）。$1=summary $2=consumer.txt $3=出力先
judge_audio() {
    local s="$1" c="$2" fails=() rate exp p1 p2
    rate=$(kv audio.rate_hz "$s"); exp=$(kv audio.expected_rate_hz "$s")
    p1=$(kv audio.peak_dbfs_ch1 "$c"); p2=$(kv audio.peak_dbfs_ch2 "$c")
    num_ok "$rate" ">= ${exp:-0} * 0.99 && x <= ${exp:-0} * 1.01" || fails+=("受信部のサンプルレート ${rate:-なし} Hz（期待 ${exp:-?} ±1%）")
    num_ok "$(kv audio.blocks "$c")" "> 0" || fails+=("受け側が音声のブロックを読めていない")
    [ "$(kv audio.channels "$c")" = 2 ] || fails+=("受け側で見たチャンネル数 $(kv audio.channels "$c")（期待 2。FR-AUD-04）")
    num_ok "$p1" ">= -6.52 && x <= -5.52" || fails+=("受け側で見た ch1 のピーク ${p1:-なし} dBFS（期待 −6.02 ±0.5）")
    num_ok "$p2" ">= -12.54 && x <= -11.54" || fails+=("受け側で見た ch2 のピーク ${p2:-なし} dBFS（期待 −12.04 ±0.5）")
    [ ${#fails[@]} -eq 0 ] && JA=PASS || JA=FAIL
    {
        echo "  音声: ${JA}  受信部 ${rate:-?} Hz（フレーム $(kv audio.frames "$s")、rtp の飛び $(kv audio.rtp_gaps "$s")）／受け側 $(kv audio.blocks "$c") ブロック、$(kv audio.rate_hz "$c") Hz、$(kv audio.channels "$c") ch、ピーク ch1 ${p1:-?} / ch2 ${p2:-?} dBFS、rtp の飛び $(kv audio.rtp_gaps "$c")、読めず $(kv audio.seq_gaps "$c")"
        for x in "${fails[@]}"; do echo "    FAIL: $x"; done
    } | tee -a "$3"
}

# 状態 JSON の確認。$1=ファイル $2=期待（"系統:config_state:state:SDP名:ポート" を ; で区切る。- は確認しない）
# 戻り値 0=一致。結果を標準出力へ
check_status() {
    local f="$1" spec="$2"
    if [ ! -s "$f" ]; then echo "NG 状態 JSON がありません: $f"; return 1; fi
    if [ "$HAVE_PY" -eq 1 ]; then
        PYTHONIOENCODING=utf-8 python3 - "$f" "$spec" "$IPC_PREFIX" <<'PY'
import json, sys
path, spec, prefix = sys.argv[1], sys.argv[2], sys.argv[3]
try:
    st = json.load(open(path, encoding="utf-8"))
except Exception as e:
    print(f"NG 状態 JSON を読めない: {e}")
    sys.exit(1)
ok = True
def ng(msg):
    global ok
    ok = False
    print("NG " + msg)
if st.get("schema") != "multiviewer.receiver.status" or st.get("version") != 1:
    ng(f"schema/version が想定と違う: {st.get('schema')} {st.get('version')}")
vids = {v.get("channel"): v for v in st.get("video", [])}
if sorted(k for k in vids if isinstance(k, int)) != [1, 2, 3, 4] or len(st.get("video", [])) != 4:
    ng(f"video の系統番号が 1〜4 の 4 つでない: {[v.get('channel') for v in st.get('video', [])]}")
for i, v in enumerate(st.get("video", [])):
    if v.get("channel") != i + 1:
        ng(f"video[{i}] の系統番号が {v.get('channel')}（配列の位置と番号がずれている）")
for item in spec.split(";"):
    ch, cs, state, sdp, port = item.split(":")
    ch = int(ch)
    v = vids.get(ch)
    if v is None:
        ng(f"系統{ch} が無い")
        continue
    got = []
    if v.get("config_state") != cs:
        ng(f"系統{ch} の config_state={v.get('config_state')}（期待 {cs}）")
    got.append(f"config_state={v.get('config_state')}")
    if state != "-":
        if v.get("state") != state:
            ng(f"系統{ch} の state={v.get('state')}（期待 {state}）")
        got.append(f"state={v.get('state')}")
    s = v.get("sdp") or {}
    if sdp != "-":
        fn = s.get("file") or ""
        if not fn.endswith("/" + sdp) and fn != sdp:
            ng(f"系統{ch} の sdp.file={fn}（期待 …/{sdp}）")
        got.append(f"sdp={fn.rsplit('/', 1)[-1]}")
    if port != "-":
        p = ((s.get("legs") or {}).get("a") or {}).get("udp_port")
        if str(p) != port:
            ng(f"系統{ch} の sdp.legs.a.udp_port={p}（期待 {port}）")
        got.append(f"port={p}")
    obj = (v.get("ipc") or {}).get("object")
    if obj != f"/{prefix}-video{ch}":
        ng(f"系統{ch} の ipc.object={obj}（期待 /{prefix}-video{ch}）")
    got.append(f"ipc={obj}")
    if cs in ("rejected", "failed"):
        if not v.get("reason"):
            ng(f"系統{ch} に理由（reason）が無い")
        got.append(f"reason={v.get('reason')}")
    if cs == "active" and state == "receiving":
        pd = v.get("path_diff") or {}
        if pd.get("available") is not False or not pd.get("reason"):
            ng(f"系統{ch} の path_diff が「取得不可＋理由」になっていない（1 系統受信のため推定値を出さないこと）: {pd}")
    print(f"  系統{ch}: " + "、".join(got))
a = st.get("audio") or {}
print(f"  音声: config_state={a.get('config_state')} state={a.get('state')} ipc={(a.get('ipc') or {}).get('object')}")
print("OK" if ok else "NG（上記）")
sys.exit(0 if ok else 1)
PY
        return $?
    fi
    # python3 が無い場合: 系統番号・設定上の状態・受信状態の並びだけを grep で確かめる
    local item ch cs state rc=0 got
    for item in ${spec//;/ }; do
        IFS=: read -r ch cs state _ _ <<<"$item"
        got=$(grep -o "\"channel\":${ch},\"config_state\":\"[a-z]*\",\"config_state_ja\":\"[^\"]*\",\"enabled\":[a-z]*,\"state\":\"[a-z_]*\"" "$f" | head -n 1)
        if [ -z "$got" ] || ! grep -q "\"config_state\":\"${cs}\"" <<<"$got" ||
            { [ "$state" != - ] && ! grep -q "\"state\":\"${state}\"" <<<"$got"; }; then
            echo "NG 系統${ch}: ${got:-見つからない}（期待 ${cs}／${state}）"; rc=1
        else
            echo "  系統${ch}: ${got}"
        fi
    done
    [ "$rc" -eq 0 ] && echo "OK（grep による簡易確認）"
    return "$rc"
}

declare -A STAGE_RES STAGE_NOTE
MAX_OK=0
LAST_P=""
PF_LIMIT=""

# --- P: 段階的な性能確認 -----------------------------------------------------
run_stage() { # $1=系統数
    local n="$1" name="P${1}" d="${OUT}/P${1}" k chs="" ok=1 perf=() s c exp
    RX_V=(); TX_V=()
    for k in $(seq 1 "$n"); do
        RX_V[$k]="${SAMPLES}/${VSDP[$k]}"; TX_V[$k]="${SAMPLES}/${VSDP[$k]}"
        chs="${chs:+${chs},}${k}"
    done
    hr
    say "${name}: 映像 ${n} 系統（$(for k in $(seq 1 "$n"); do printf '%s=%s ' "$k" "${VSDP[$k]}"; done)）＋音声 ${AUDIO_SDP_NAME}"
    run_case "$name" "" "$chs"
    s="${d}/summary.txt"; c="${d}/consumer.txt"
    : >"${d}/judge.txt"
    if [ "$CASE_RX_STARTED" -ne 1 ] || [ ! -s "$s" ] || [ ! -s "$c" ]; then
        STAGE_RES[$n]=FAIL; STAGE_NOTE[$n]="受信部または受け側の集計が無い（${d}）"
        say "  ${name}: FAIL（${STAGE_NOTE[$n]}）"
        return
    fi
    LAST_P="$n"
    for k in $(seq 1 "$n"); do
        judge_rx_video "$s" "$k" "$RUN_S" "${d}/judge.txt"
        [ "$JR" = PASS ] || { ok=0; perf+=("受信部 系統${k}"); }
        exp=$(kv "video${k}.expected_rate" "$s")
        judge_con_video "$c" "$k" "${exp:-59.94}" "${d}/judge.txt"
        [ "$JC" = PASS ] || { ok=0; perf+=("受け側 系統${k}"); }
    done
    judge_audio "$s" "$c" "${d}/judge.txt"
    [ "$JA" = PASS ] || { ok=0; perf+=("音声"); }
    [ "$CASE_TX_RC" = 0 ] || { ok=0; perf+=("送信プログラムの終了コード ${CASE_TX_RC}"); }
    echo "  受け側の周期: $(kv consumer.tick_rate_hz "$c") Hz、最大の遅れ $(kv consumer.tick_late_max_ms "$c") ms、5ms 超の遅れ $(kv consumer.ticks_late_over_5ms "$c") 回" | tee -a "${d}/judge.txt"
    {
        echo "  CPU（${CPU_WIN:-?} 秒間）: 受信部 ${CPU_RX:-?}%、送信 ${CPU_TX:-?}%、受け側 ${CPU_CON:-?}%、全体の使用率 ${CPU_SYS:-?}%（${NCPU} CPU）、steal ${CPU_STEAL:-?}%"
        if [ -s "${d}/cpu-threads.txt" ]; then
            echo "  受信部のスレッドごとの CPU（多い順に 8 つ。${d}/cpu-threads.txt）:"
            sed -n '2,9p' "${d}/cpu-threads.txt" | sed 's/^/    /'
        fi
        echo "  ページフォルト（計測時間中、受信部）: minflt $(kv receiver.minflt_delta "${d}/cpu.txt")、majflt $(kv receiver.majflt_delta "${d}/cpu.txt")。システム全体: 直接回収 $(kv vm.allocstall_delta "${d}/cpu.txt")、compaction の停止 $(kv vm.compact_stall_delta "${d}/cpu.txt")"
        echo "  到着の途切れ（${d}/stall-analysis.txt）:"
        grep '^  系統[0-9]: 最大の間隔' "${d}/stall-analysis.txt" | sed 's/^/  /'
        echo "  MTL のスケジューラへのセッションの割り当て（receiver.log の \"succ on sch\"）: $(sch_summary "${d}/mtl-sch-receiver.txt")"
        echo "    （${d}/mtl-sch-receiver.txt。スケジューラ 1 つ＝lcore に固定されたスレッド 1 本）"
    } | tee -a "${d}/judge.txt"
    if [ "$ok" -eq 1 ]; then
        STAGE_RES[$n]=PASS; STAGE_NOTE[$n]="全系統でレート ±2%・欠け 1% 以下・並びの乱れなし"
        MAX_OK=$n
    else
        STAGE_RES[$n]=FAIL; STAGE_NOTE[$n]="不成立: ${perf[*]}"
    fi
    say "  ${name}: ${STAGE_RES[$n]}  ${STAGE_NOTE[$n]}"
}

# --- F: 1 系統の送信だけを止める ----------------------------------------------
# 判定は 3 通り: PASS／FAIL／観測できず（観測できる時間がなかった。受け側や状態 JSON の取得が、停止より
# 前に終わっていた等）。「観測できず」は FAIL と区別して示すが、終了コードでは合格に数えない
run_fault() {
    local n="$1" d="${OUT}/F" k chs="" s c exp ok2=1 ok3=1 ok4=1 sd sg rd st_spec note="" age hi f2
    local obs3=1 obs4=1 obs_st=1
    F_WHY3=""; F_WHY4=""
    RX_V=(); TX_V=()
    for k in $(seq 1 "$n"); do
        RX_V[$k]="${SAMPLES}/${VSDP[$k]}"; TX_V[$k]="${SAMPLES}/${VSDP[$k]}"
        chs="${chs:+${chs},}${k}"
    done
    hr
    say "F: 映像 ${n} 系統＋音声。送信開始から ${STOP_AT} 秒で系統${STOP_CH} の送信だけを止める"
    run_case F "${STOP_CH}@${STOP_AT}" "$chs"
    s="${d}/summary.txt"; c="${d}/consumer.txt"
    : >"${d}/judge.txt"
    F_C2=FAIL; F_C3=FAIL; F_C4=FAIL
    if [ "$CASE_RX_STARTED" -ne 1 ] || [ ! -s "$s" ] || [ ! -s "$c" ]; then
        F_NOTE="受信部または受け側の集計が無い（${d}）"
        say "  F: ${F_NOTE}"
        return
    fi
    grep -q "映像 系統${STOP_CH} の送信を止めた" "${d}/tx.log" || { ok2=0; ok3=0; ok4=0; note="送信プログラムが系統${STOP_CH} を止めていない（tx.log）"; }

    # 観測できる時間があったか（受け側の終了時点での「最後の到着からの経過」と、状態 JSON の内容の時刻）
    age=$(kv "ch${STOP_CH}.last_arrival_age_at_end_ms" "$c")
    f2=$(kv "ch${STOP_CH}.fields" "$c")
    hi=$(awk -v h="$HOLD_MS" 'BEGIN { printf "%.1f", h + 16.7 + 5 }')
    echo "  時刻（送信開始＝0 秒）: 系統${STOP_CH} の停止 ${STOP_AT} 秒（送信側の時計）、受け側の停止 ${CASE_REL_CON_END:-?} 秒（その時点で系統${STOP_CH} の最後の到着から ${age:-?} ms）、状態 JSON の複写 ${CASE_REL_CAP:-?} 秒（内容は ${CASE_CAP_WRITTEN:-?} 秒の時点）" |
        tee -a "${d}/judge.txt"
    if num_ok "$f2" "> 0"; then
        if [ "$(kv "ch${STOP_CH}.stale_events" "$c")" = 0 ] && ! num_ok "$age" "> ${HOLD_MS} + 50"; then
            obs3=0; F_WHY3="受け側が、系統${STOP_CH} の最後の到着から ${age:-?} ms で終了した（${HOLD_MS} ms を超えるまで読んでいない）"
        fi
        if [ "$(kv "ch${STOP_CH}.sig_nosignal_events" "$c")" = 0 ] && ! num_ok "$age" "> 1700"; then
            obs4=0; F_WHY4="受け側が、系統${STOP_CH} の最後の到着から ${age:-?} ms で終了した（約 1 秒の判定を待っていない）"
        fi
    else
        ok3=0; ok4=0
        echo "    FAIL: 受け側が系統${STOP_CH} を 1 枚も読めていない" | tee -a "${d}/judge.txt"
    fi
    if ! num_ok "$CASE_CAP_WRITTEN" ">= ${STOP_AT} + 1.5"; then
        obs_st=0; obs4=0
        F_WHY4="${F_WHY4:+${F_WHY4}／}status-after-stop.json の内容が送信開始から ${CASE_CAP_WRITTEN:-?} 秒の時点のもの（停止 ${STOP_AT} 秒＋1.5 秒より前）"
    fi

    # 確認2: 他の系統は受信を続ける（受け側は送信終了の 2 秒前まで読む）
    for k in $(seq 1 "$n"); do
        [ "$k" = "$STOP_CH" ] && continue
        judge_rx_video "$s" "$k" "$RUN_S" "${d}/judge.txt"; [ "$JR" = PASS ] || ok2=0
        exp=$(kv "video${k}.expected_rate" "$s")
        judge_con_video "$c" "$k" "${exp:-59.94}" "${d}/judge.txt"; [ "$JC" = PASS ] || ok2=0
        if [ "$(kv "ch${k}.stale_events" "$c")" != 0 ] || [ "$(kv "ch${k}.ticks_nosignal" "$c")" != 0 ] ||
            [ "$(kv "ch${k}.tile_final" "$c")" != picture ]; then
            ok2=0
            echo "    FAIL: 系統${k} が途中で保持不可になった（保持不可 $(kv "ch${k}.stale_events" "$c") 回、保持不可の周期 $(kv "ch${k}.ticks_nosignal" "$c")、最後のタイル $(kv "ch${k}.tile_final" "$c")）" | tee -a "${d}/judge.txt"
        fi
    done
    judge_audio "$s" "$c" "${d}/judge.txt"; [ "$JA" = PASS ] || ok2=0
    # 止めた系統（受け側の判断と、受信部の状態表示）
    sd=$(kv "ch${STOP_CH}.stale_delay_ms_last" "$c")
    sg=$(kv "ch${STOP_CH}.sig_nosignal_delay_ms_last" "$c")
    rd=$(kv "video${STOP_CH}.no_signal_delay_ms" "$s")
    {
        echo "  止めた系統${STOP_CH}: 受信部のフィールド $(kv "video${STOP_CH}.fields" "$s")（並びの乱れ $(kv "video${STOP_CH}.parity_errors" "$s")）、受け側 ${f2:-?} 枚（並びの乱れ $(kv "ch${STOP_CH}.parity_errors" "$c")、逆行 $(kv "ch${STOP_CH}.rtp_backwards" "$c")）"
        echo "    受け側の「保持不可」（FR-CMP-12、保持上限 ${HOLD_MS} ms）: $(kv "ch${STOP_CH}.stale_events" "$c") 回、最後の到着から ${sd:-?} ms で判断（期待 ${HOLD_MS}〜${hi}。AC-CMP-08 の出力 1 周期 16.7ms の幅に、受け側の周期の揺れ 5ms を加えた。受け側の周期の最大の遅れ $(kv consumer.tick_late_max_ms "$c") ms）"
        echo "    受信部の状態表示「信号なし」（FR-GUI-11）: 受け側で見て最後の到着から ${sg:-?} ms、受信部の判定 ${rd:-?} ms（期待 900〜1600）、最終状態 $(kv "video${STOP_CH}.state_final" "$s")"
        echo "    最後のタイル: $(kv "ch${STOP_CH}.tile_final" "$c")（期待 nosignal）"
        [ "$obs3" -eq 0 ] && echo "    確認3 は観測できず: ${F_WHY3}"
        [ "$obs4" -eq 0 ] && echo "    確認4 は観測できず: ${F_WHY4}"
    } | tee -a "${d}/judge.txt"
    if [ "$obs3" -eq 1 ]; then
        [ "$(kv "ch${STOP_CH}.stale_events" "$c")" = 1 ] && num_ok "$sd" ">= ${HOLD_MS} && x <= ${hi}" &&
            [ "$(kv "ch${STOP_CH}.tile_final" "$c")" = nosignal ] || ok3=0
    fi
    if [ "$obs4" -eq 1 ]; then
        [ "$(kv "ch${STOP_CH}.sig_nosignal_events" "$c")" = 1 ] && num_ok "$sg" ">= 900 && x <= 1600" &&
            num_ok "$rd" ">= 900 && x <= 1600" || ok4=0
    fi
    # 2 つの判断は独立（AC-CMP-08）: 保持不可が先に、信号なしが後に来る
    if [ "$obs3" -eq 1 ] && [ "$obs4" -eq 1 ] && [ "$ok3" -eq 1 ] && [ "$ok4" -eq 1 ] && ! num_ok "$sd" "< ${sg}"; then
        ok3=0; ok4=0
        echo "    FAIL: 保持不可（${sd} ms）が信号なし（${sg} ms）より後になった（AC-CMP-08）" | tee -a "${d}/judge.txt"
    fi
    # 止めた 2.5 秒後の状態 JSON（止めた系統は信号なし、他は受信中）
    st_spec=""
    for k in 1 2 3 4; do
        if [ "$k" -le "$n" ]; then
            if [ "$k" = "$STOP_CH" ]; then st_spec+="${k}:active:no_signal:${VSDP[$k]}:${VPORT[$k]};"
            else st_spec+="${k}:active:receiving:${VSDP[$k]}:${VPORT[$k]};"; fi
        else
            st_spec+="${k}:unconfigured:-:-:-;"
        fi
    done
    echo "  止めた 2.5 秒後の状態 JSON（status-after-stop.json。内容は送信開始から ${CASE_CAP_WRITTEN:-?} 秒の時点）:" | tee -a "${d}/judge.txt"
    if [ "$obs_st" -eq 1 ]; then
        check_status "${d}/status-after-stop.json" "${st_spec%;}" | sed 's/^/  /' | tee -a "${d}/judge.txt"
        [ "${PIPESTATUS[0]}" -eq 0 ] || { ok2=0; ok4=0; }
    else
        echo "    観測できず（停止の後に書かれた内容ではない）" | tee -a "${d}/judge.txt"
    fi
    [ "$ok2" -eq 1 ] && F_C2=PASS
    if [ "$ok3" -eq 0 ]; then F_C3=FAIL; elif [ "$obs3" -eq 0 ]; then F_C3=観測できず; else F_C3=PASS; fi
    if [ "$ok4" -eq 0 ]; then F_C4=FAIL; elif [ "$obs4" -eq 0 ]; then F_C4=観測できず; else F_C4=PASS; fi
    F_NOTE="${note:-映像 ${n} 系統で系統${STOP_CH} を停止: 保持不可 ${sd:-?} ms、信号なし ${sg:-?} ms（受信部 ${rd:-?} ms）}"
    say "  F: 確認2 ${F_C2}／確認3 ${F_C3}／確認4 ${F_C4}"
}

# --- B: 不正な SDP を混ぜて起動する ---------------------------------------------
run_badsdp() {
    local d="${OUT}/B" s c k ok=1 exp missing
    missing="${d}/does-not-exist.sdp"
    RX_V=(); TX_V=()
    RX_V[1]="${SAMPLES}/${VSDP[1]}"; TX_V[1]="${SAMPLES}/${VSDP[1]}"
    RX_V[2]="${SAMPLES}/${VSDP[2]}"; TX_V[2]="${SAMPLES}/${VSDP[2]}"
    RX_V[3]="${SAMPLES}/ng-video-rgb.sdp"
    RX_V[4]="$missing"
    hr
    say "B: 系統1・2 は正しい SDP、系統3 は対応範囲外（ng-video-rgb.sdp）、系統4 は存在しないファイル。送信は系統1・2 と音声"
    mkdir -p "$d"
    run_case B "" "1,2,3,4"
    s="${d}/summary.txt"; c="${d}/consumer.txt"
    : >"${d}/judge.txt"
    B_C5=FAIL
    if [ "$CASE_RX_STARTED" -ne 1 ]; then
        B_NOTE="不正な SDP を含めると受信部が起動しなかった"
        say "  B: FAIL（${B_NOTE}）"
        return
    fi
    if [ ! -s "$s" ] || [ ! -s "$c" ]; then
        B_NOTE="受信部または受け側の集計が無い（${d}）"
        say "  B: FAIL（${B_NOTE}）"
        return
    fi
    for k in 1 2; do
        judge_rx_video "$s" "$k" "$RUN_S" "${d}/judge.txt"; [ "$JR" = PASS ] || ok=0
        exp=$(kv "video${k}.expected_rate" "$s")
        judge_con_video "$c" "$k" "${exp:-59.94}" "${d}/judge.txt"; [ "$JC" = PASS ] || ok=0
    done
    judge_audio "$s" "$c" "${d}/judge.txt"; [ "$JA" = PASS ] || ok=0
    {
        for k in 3 4; do
            echo "  系統${k}: 受信部 config_state=$(kv "video${k}.config_state" "$s")、理由「$(kv "video${k}.reason" "$s")」／受け側のタイル $(kv "ch${k}.tile_final" "$c")（映像 $(kv "ch${k}.fields" "$c") 枚）"
            grep -m1 "映像 系統${k}: SDP 拒否" "${d}/receiver.log" | sed 's/^/    ログ: /'
        done
    } | tee -a "${d}/judge.txt"
    for k in 3 4; do
        [ "$(kv "video${k}.config_state" "$s")" = rejected ] && [ -n "$(kv "video${k}.reason" "$s")" ] &&
            [ "$(kv "ch${k}.tile_final" "$c")" = rejected ] && [ "$(kv "ch${k}.fields" "$c")" = 0 ] &&
            grep -q "映像 系統${k}: SDP 拒否" "${d}/receiver.log" || ok=0
    done
    # 受信部の結果: 受信部が自分で書いた receiver.result（summary）と、終了直前のログ「結果:」で判定する。
    # 終了コードは timeout を通して得るため、timeout の実装によっては受信部の値が残らない（1b の初回の
    # 検証では 124＝timeout の値になった）。終了コードは参考として示し、受信部の値と食い違うときだけ FAIL にする
    local res line
    res=$(kv receiver.result "$s")
    line=$(grep -m1 '^結果: ' "${d}/receiver.log")
    {
        echo "  受信部の結果: receiver.result=${res:-なし}（期待 2＝拒否した SDP がある）、ログ「${line:-（なし）}」"
        echo "    終了コード ${CASE_RX_RC}（停止に ${CASE_RX_STOP_S:-?} 秒。timeout ${TO_KEEP[*]:-（--preserve-status なし）}。${TIMEOUT_VER:-?}）"
    } | tee -a "${d}/judge.txt"
    [ "$res" = 2 ] || ok=0
    if [ -n "$line" ] && ! grep -q '^結果: 拒否した SDP がある' <<<"$line"; then
        ok=0; echo "    FAIL: ログの「結果:」が receiver.result=2 と食い違う" | tee -a "${d}/judge.txt"
    fi
    case "$CASE_RX_RC" in
        2) ;;
        124)
            if [ ${#TO_KEEP[@]} -eq 0 ]; then
                echo "    注意: 終了コード 124 は timeout の値（この timeout は --preserve-status を使えない）。判定は receiver.result とログで行った" | tee -a "${d}/judge.txt"
            else
                ok=0; echo "    FAIL: --preserve-status を付けても終了コードが 124（期待 2）" | tee -a "${d}/judge.txt"
            fi
            ;;
        *)
            if num_ok "$CASE_RX_RC" ">= 128"; then
                echo "    注意: 受信部は停止の途中で強制終了された（終了コード ${CASE_RX_RC}、停止に ${CASE_RX_STOP_S:-?} 秒）。判定は receiver.result で行った" | tee -a "${d}/judge.txt"
            else
                ok=0; echo "    FAIL: 終了コード ${CASE_RX_RC} が receiver.result=${res:-なし} と食い違う" | tee -a "${d}/judge.txt"
            fi
            ;;
    esac
    echo "  受信中の状態 JSON（status-running.json）:" | tee -a "${d}/judge.txt"
    check_status "${d}/status-running.json" \
        "1:active:receiving:${VSDP[1]}:${VPORT[1]};2:active:receiving:${VSDP[2]}:${VPORT[2]};3:rejected:rejected:ng-video-rgb.sdp:-;4:rejected:rejected:-:-" |
        sed 's/^/  /' | tee -a "${d}/judge.txt"
    [ "${PIPESTATUS[0]}" -eq 0 ] || ok=0
    [ "$ok" -eq 1 ] && B_C5=PASS
    B_NOTE="系統3（RGB）・系統4（ファイルなし）を拒否し、系統1・2 と音声は受信"
    say "  B: 確認5 ${B_C5}"
}

# --- 確認1: 系統番号の一貫性（設定・ログ・統計・共有メモリ・送信側の画素） ----------
check_channels() { # $1=P の系統数
    local n="$1" d="${OUT}/P${1}" s c k ok=1 spec=""
    s="${d}/summary.txt"; c="${d}/consumer.txt"
    : >"${d}/channels.txt"
    for k in $(seq 1 "$n"); do
        local f=() sdp
        sdp=$(kv "video${k}.sdp" "$s")
        [ "${sdp##*/}" = "${VSDP[$k]}" ] || f+=("summary の video${k}.sdp=${sdp##*/}")
        [ "$(kv "video${k}.sdp.a.udp_port" "$s")" = "${VPORT[$k]}" ] || f+=("summary の video${k}.sdp.a.udp_port=$(kv "video${k}.sdp.a.udp_port" "$s")")
        [ "$(kv "video${k}.channel" "$s")" = "$k" ] || f+=("summary の video${k}.channel=$(kv "video${k}.channel" "$s")")
        grep -q "映像 系統${k}: 受信を有効化（${VSDP[$k]}、" "${d}/receiver.log" || f+=("receiver.log に「映像 系統${k}: 受信を有効化（${VSDP[$k]}、…」が無い")
        grep -q "\"channel\":${k}," "${d}/stats.jsonl" || f+=("stats.jsonl に \"channel\":${k} の行が無い")
        [ "$(kv "ch${k}.header_channel" "$c")" = "$k" ] || f+=("共有メモリ ${IPC_PREFIX}-video${k} のヘッダの系統番号 $(kv "ch${k}.header_channel" "$c")")
        [ "$(kv "ch${k}.slot_channel_errors" "$c")" = 0 ] || f+=("共有メモリのスロットの系統番号の不一致 $(kv "ch${k}.slot_channel_errors" "$c")")
        num_ok "$(kv "ch${k}.tag_ok" "$c")" "> 0" && [ "$(kv "ch${k}.tag_channel_errors" "$c")" = 0 ] ||
            f+=("送信側が画素に書いた系統番号: 一致 $(kv "ch${k}.tag_ok" "$c")／不一致 $(kv "ch${k}.tag_channel_errors" "$c")")
        grep -q "^tx.video${k}.sdp=.*/${VSDP[$k]}\$" "${d}/tx.log" || f+=("tx.log の tx.video${k}.sdp が ${VSDP[$k]} でない")
        if [ ${#f[@]} -eq 0 ]; then
            echo "  系統${k}: OK  設定 --video${k}-sdp ${VSDP[$k]}（:${VPORT[$k]}）＝ログ＝summary＝stats.jsonl＝/dev/shm/${IPC_PREFIX}-video${k}（ヘッダ・スロット）＝送信側の画素の系統番号 ${k}（$(kv "ch${k}.tag_ok" "$c") 枚）"
        else
            ok=0
            echo "  系統${k}: NG"; for x in "${f[@]}"; do echo "    NG: $x"; done
        fi
        spec+="${k}:active:receiving:${VSDP[$k]}:${VPORT[$k]};"
    done >>"${d}/channels.txt"
    for k in $(seq $(( n + 1 )) 4); do spec+="${k}:unconfigured:-:-:-;"; done
    {
        echo "  状態 JSON（status-running.json）:"
        check_status "${d}/status-running.json" "${spec%;}" | sed 's/^/  /'
    } >>"${d}/channels.txt"
    grep -q '^  *NG' "${d}/channels.txt" && ok=0
    cat "${d}/channels.txt"
    [ "$ok" -eq 1 ] && C1=PASS || C1=FAIL
}

# --- S: MTL のスケジューラの分割（ステップ1c）---------------------------------------
# 構成の自動決定（PLANS が空のとき）。CPU 0 は受信部の main lcore（EAL の初期化用。スケジューラは載らない）
# で、受信部の受信スレッド・監視、受け側、OS 用に空けておく（受信部のスケジューラ以外のスレッドは CPU に固定
# されない。MTL は rte_eal_init を別スレッドで呼ぶため）。受信部のスケジューラ s 個は CPU 1〜s。送信は 4 系統を
# 帯域枠 1300 で 2 つのスケジューラに分け、残った CPU の上位 2 つで動かす。残りが 1 つだけなら CPU 0 とその
# 1 つ（すべての CPU でビジーポーリングのスレッドが動くため、受信スレッド・監視・受け側はそれらと CPU を分け合う）。
# 送信も分けるのは、送信側の 1 本のスケジューラが 4 系統分の sendto（ループバックでは受け取り側のカーネルの
# 処理もこの CPU で行われる）を担って頭打ちになると、受信部の分割の効果を判定できないため。
# 受信の帯域枠: 1080i59.94 10bit の 1 系統は 1294 Mbps（1 ポート）。2600＝2 系統（2588）＋音声（2600/1000＝2）、
# 1300＝1 系統（1294）＋音声（1）。0＝MTL の既定（31068 Mbps。4 系統とも 1 つに載る）
# 送信の帯域枠（ステップ1d で訂正）: MTL の送信は 1080i の 1 系統を 647 Mbps と数え（st20_tx_create が高さを
# 半分にし、st20_get_bandwidth_bps がさらに半分にする）、音声は帯域枠 ÷ 300。2600 では 4 系統（2588）＋音声（8）
# が 1 つに収まり分かれない（ステップ1c の s1・s2 で送信が 1 スレッドだった原因）。1300＝2 系統（1294）＋音声（4）
auto_plans() {
    local s q l t out=""
    for s in $SPLITS; do
        case "$s" in
            1) q=0; l="1" ;;
            2) q=2600; l="1-2" ;;
            4) q=1300; l="1-4" ;;
            *) say "SPLITS の ${s} は飛ばします（1・2・4 のみ。4 系統を ${s} つのスケジューラに均等には分けられない）。" >&2; continue ;;
        esac
        if [ $(( NCPU - 1 - s )) -ge 2 ]; then
            t="$(( NCPU - 2 )),$(( NCPU - 1 ))"
        elif [ $(( NCPU - 1 - s )) -eq 1 ]; then
            t="0,$(( NCPU - 1 ))"
        else
            say "SPLITS の ${s} は飛ばします（CPU ${NCPU} 個では、受信部の lcore ${l} と送信の CPU を分けられない）。" >&2
            continue
        fi
        out+="s${s}:${q}:${l}:${t}:1300 "
    done
    printf '%s\n' "$out"
}
# T（ステップ1d）の構成。名前だけなら既定の構成に置き換える。空なら不明
t_plan_spec() {
    case "$1" in
        t1) echo "t1:0:1:2,3:1300" ;;       # 受信部 1 個（lcore 1）、送信 2 個（CPU 2,3）。主
        t2) echo "t2:2600:1-2:0,3:1300" ;;  # 受信部 2 個（lcore 1-2）、送信 2 個（CPU 0,3）。CPU が重ならない
        t2x) echo "t2x:2600:1-2:2,3:1300" ;; # 依頼の表どおり（受信部の lcore 2 と送信の CPU 2 が重なる）
        *:*:*:*:*) echo "$1" ;;
        *) echo "" ;;
    esac
}
# CPU の並び（例 "1-4"、"4,5"）の個数
cpulist_count() {
    awk -v s="$1" 'BEGIN { n = split(s, p, ","); c = 0
        for (i = 1; i <= n; i++) { if (split(p[i], r, "-") == 2) c += r[2] - r[1] + 1; else if (p[i] != "") c++ }
        print c }'
}
# 配列の要素を「、」でつなぐ
join_ja() { local out="" x; for x in "$@"; do out+="${out:+、}${x}"; done; printf '%s' "$out"; }

declare -A SP_RES SP_NOTE SP_I1 SP_I2 SP_I3 SP_TXOK SP_NSCH SP_LC SP_TXSCH SP_TXEXP SP_CPUFULL
SP_NAMES=()
TP_NAMES=()
AUTO_PLANS=0
# $1=名前 $2=受信部の帯域枠 $3=受信部の lcore $4=送信の CPU $5=送信の帯域枠 $6=試験（S または T。省略時 S）
# S（ステップ1c）と T（ステップ1d）は同じ 3 点で判定する。T だけ「測定不能」（VM の CPU 不足）を区別する
run_split() {
    local name="$1" kind="${6:-S}" k s c j exp x
    local d="${OUT}/${kind}-$1"
    # run_case へ渡す（bash の local は、ここから呼んだ関数にも見える。run_split を出ると元に戻る）
    local CASE_RX_QUOTA="$2" CASE_RX_LCORES="$3" CASE_TX_CPUS="$4" CASE_TX_QUOTA="$5" RUN_S="$SPLIT_RUN_S"
    local cfg lcount
    lcount=$(cpulist_count "$3")
    cfg="受信部: 帯域枠 $( [ "$2" = 0 ] && echo "MTL の既定（31068 Mbps）" || echo "$2 Mbps" )、lcore ${3}（CPU 0 は main lcore）／送信: CPU ${4}（スレッド）、帯域枠 $( [ "$5" = 0 ] && echo "MTL の既定" || echo "$5 Mbps" )"
    if [ "$kind" = T ]; then TP_NAMES+=("$name"); else SP_NAMES+=("$name"); fi
    SP_LC[$name]=$lcount
    RX_V=(); TX_V=()
    for k in 1 2 3 4; do RX_V[$k]="${SAMPLES}/${VSDP[$k]}"; TX_V[$k]="${SAMPLES}/${VSDP[$k]}"; done
    hr
    say "${kind}-${name}: 映像 4 系統＋音声、${RUN_S} 秒。${cfg}"
    run_case "${kind}-${name}" "" "1,2,3,4"
    s="${d}/summary.txt"; c="${d}/consumer.txt"; j="${d}/judge.txt"
    : >"$j"
    {
        echo "構成 ${name}: ${cfg}"
        echo "  受信部: $(cat "${d}/command-receiver.txt" 2>/dev/null)"
        echo "  送信  : $(cat "${d}/command-tx.txt" 2>/dev/null)"
    } >"${d}/split-summary.txt"
    if [ "$CASE_RX_STARTED" -ne 1 ] || [ ! -s "$s" ] || [ ! -s "$c" ]; then
        SP_RES[$name]=FAIL; SP_NOTE[$name]="受信部または受け側の集計が無い（${d}。receiver.log、tx.log を参照）"
        SP_I1[$name]=-; SP_I2[$name]=-; SP_I3[$name]=-; SP_TXOK[$name]=?; SP_NSCH[$name]=99
        SP_TXSCH[$name]=$(kv tx.sch_video_count "${d}/tx.log"); SP_TXEXP[$name]=$(kv tx.sch_expected "${d}/tx.log"); SP_CPUFULL[$name]=0
        echo "  結果: FAIL（${SP_NOTE[$name]}）" >>"${d}/split-summary.txt"
        say "  ${kind}-${name}: FAIL（${SP_NOTE[$name]}）"
        return
    fi

    # --- 1. 4 系統とも 59.940 フィールド/秒（欠け 1% 以下、並びの乱れなし）---
    local i1=PASS f1=() rl=()
    for k in 1 2 3 4; do
        judge_rx_video "$s" "$k" "$RUN_S" "$j"
        [ "$JR" = PASS ] || { i1=FAIL; f1+=("受信部 系統${k}"); }
        exp=$(kv "video${k}.expected_rate" "$s")
        judge_con_video "$c" "$k" "${exp:-59.94}" "$j"
        [ "$JC" = PASS ] || { i1=FAIL; f1+=("受け側 系統${k}"); }
        rl+=("系統${k} $(kv "video${k}.rate_fps" "$s")/s（欠け $(kv "video${k}.incomplete" "$s")/$(kv "video${k}.fields" "$s")、損失 $(kv "video${k}.mtl.a.lost" "$s")、並びの乱れ $(kv "video${k}.parity_errors" "$s")）")
    done
    judge_audio "$s" "$c" "$j"
    [ "$JA" = PASS ] || { i1=FAIL; f1+=("音声"); }

    # 送信が 59.94/s を出せたか（出せなければ受信部の判定にならない）
    local txs txok=1 txl=() tf tr
    txs=$(kv tx.seconds "${d}/tx.log")
    for k in 1 2 3 4; do
        tf=$(kv "tx.video${k}.frames_sent" "${d}/tx.log"); [ -n "$tf" ] || tf=$(kv "tx.video${k}.fields" "${d}/tx.log")
        tr=$(awk -v f="${tf:-0}" -v t="${txs:-0}" 'BEGIN { if (t > 0) printf "%.3f", f / t; else print "?" }')
        txl+=("系統${k} ${tr}/s")
        num_ok "$tr" ">= 59.94 * 0.97" || txok=0
    done
    [ "$CASE_TX_RC" = 0 ] || txok=0
    # 送信のスケジューラ（ステップ1d）: 映像が載った sch の種類（MTL の st20p_tx_get_sch_idx）、帯域枠からの予想、
    # スケジューラのスレッドの本数（送信プログラムの tx.log）
    local txsch txexp txthr
    txsch=$(kv tx.sch_video_count "${d}/tx.log"); txexp=$(kv tx.sch_expected "${d}/tx.log")
    txthr=$(sed -n 's/^送信側の MTL のスケジューラ: スレッド \([0-9][0-9]*\) 本.*/\1/p' "${d}/tx.log" 2>/dev/null | head -n 1)

    # --- 2. スケジューラが複数作られ、系統が分散している ---
    local schs=() nsch maxv minv logn a_sch sk cpus chs thr_ok=1 cpul=() sl=() i2 n2=() ids
    for k in 1 2 3 4; do schs+=("$(kv "video${k}.mtl.sch" "$s")"); done
    nsch=$(printf '%s\n' "${schs[@]}" | grep -E '^[0-9]+$' | sort -u | wc -l | tr -d ' ')
    read -r maxv minv < <(printf '%s\n' "${schs[@]}" | grep -E '^[0-9]+$' | sort | uniq -c |
        awk '{ if (mx == "" || $1 > mx) mx = $1; if (mn == "" || $1 < mn) mn = $1 } END { print mx + 0, mn + 0 }')
    logn=$(grep -oE 'create_with_mask, succ on sch [0-9]+' "${d}/mtl-sch-receiver.txt" 2>/dev/null | awk '{ print $NF }' | sort -u | wc -l | tr -d ' ')
    # 音声のスケジューラ（MTL のログ「st30_rx_create(sch,session), succ on …」）
    a_sch=$(sed -n 's/.*st30_rx_create(\([0-9][0-9]*\),.*/\1/p' "${d}/mtl-sch-receiver.txt" 2>/dev/null | head -n 1)
    ids=$( { printf '%s\n' "${schs[@]}"; [ -n "$a_sch" ] && echo "$a_sch"; } | grep -E '^[0-9]+$' | sort -un)
    for sk in $ids; do
        cpus=$(kv "mtl.sch${sk}.cpus_allowed" "$s")
        chs=""
        for k in 1 2 3 4; do [ "${schs[$((k - 1))]}" = "$sk" ] && chs+="${chs:+、}映像 系統${k}"; done
        [ "$a_sch" = "$sk" ] && chs+="${chs:+、}音声"
        sl+=("sch ${sk}: スレッド mtl_sch_${sk}（tid $(kv "mtl.sch${sk}.tid" "$s")）動いてよい CPU ${cpus:-?}、最後に動いた CPU $(kv "mtl.sch${sk}.last_cpu" "$s")。${chs}")
        [[ "$cpus" =~ ^[0-9]+$ ]] || thr_ok=0   # スケジューラは 1 つの CPU に固定されているはず
        cpul+=("${cpus:-?}")
    done
    [ "$(printf '%s\n' "${cpul[@]}" | sort -u | wc -l | tr -d ' ')" = "${#cpul[@]}" ] || thr_ok=0  # 互いに別の CPU
    if [ "$2" = 0 ]; then
        i2="対象外"
        n2+=("分割しない基準（帯域枠は MTL の既定）")
    else
        i2=PASS
        [ "${nsch:-0}" -ge 2 ] || { i2=FAIL; n2+=("映像が載ったスケジューラが ${nsch:-0} 個（2 個以上のはず）"); }
        [ $(( ${maxv:-0} - ${minv:-0} )) -le 1 ] || { i2=FAIL; n2+=("系統の偏り（1 つのスケジューラに最大 ${maxv} 系統、最小 ${minv} 系統）"); }
        [ "$logn" = "$nsch" ] || { i2=FAIL; n2+=("MTL のログ（create_with_mask, succ on sch）では ${logn} 個、summary では ${nsch} 個"); }
        [ "$thr_ok" -eq 1 ] || { i2=FAIL; n2+=("スケジューラのスレッドが、それぞれ別の 1 つの CPU に固定されていない（${cpul[*]}）"); }
        if [ "$AUTO_PLANS" -eq 1 ] && [ "${nsch:-0}" != "$lcount" ]; then
            i2=FAIL; n2+=("スケジューラの数 ${nsch:-0} が受信部の lcore の数 ${lcount} と違う")
        fi
    fi

    # --- 3. どのスレッドも飽和していない ---
    local i3=PASS f3=() n3=() busy busyl socks drops rcvbuf thr_hi thr_pct schcpu loops
    busy=$(grep -oE 'RX_VIDEO_SESSION\([0-9]+,[0-9]+\): throughput [0-9.]+ Mb/s, cpu busy [0-9.]+' "${d}/mtl-stat-receiver.txt" 2>/dev/null |
        awk '{ v = $NF + 0; if (n == 0 || v > m) m = v; n++ } END { if (n) printf "%.1f", m }')
    busyl=$(grep -oE 'RX_VIDEO_SESSION\([0-9]+,[0-9]+\): throughput [0-9.]+ Mb/s, cpu busy [0-9.]+' "${d}/mtl-stat-receiver.txt" 2>/dev/null |
        awk '{ split($1, a, /[(),:]/); k = "sch" a[2] " session " a[3]; v = $NF + 0; if (!(k in m) || v > m[k]) m[k] = v }
             END { for (k in m) printf "%s 最大 %.1f、", k, m[k] }' | sed 's/、$//')
    socks=$(kv udp.rx_sockets "${d}/udp.txt"); drops=$(kv udp.rx_drops_delta "${d}/udp.txt"); rcvbuf=$(kv udp.snmp.RcvbufErrors_delta "${d}/udp.txt")
    # 受信部のスレッドのうち、スケジューラ以外で最も忙しいもの（cpu-threads.txt は多い順）
    thr_hi=$(awk '/^送信/ { exit } /%  tid / && $4 !~ /^mtl_sch_/ { print; exit }' "${d}/cpu-threads.txt" 2>/dev/null | sed 's/^ *//; s/   */ /g')
    thr_pct=$(awk '{ sub(/%/, "", $1); print $1; exit }' <<<"$thr_hi")
    # cpu-threads.txt の 1 行: 使用率% tid TID 名前 最後に動いた CPU n 動いてよい CPU list（$1 $3 $4 $7 $10）
    schcpu=$(awk '/^送信/ { exit } /%  tid / && $4 ~ /^mtl_sch_/ { printf "%s %s（CPU %s、動いてよい CPU %s）、", $4, $1, $7, $10 }' "${d}/cpu-threads.txt" 2>/dev/null | sed 's/、$//')
    # MTL の「SCH(0:sch_0): tasklets 2, lcore 1(t_pid: 2421), avg loop 7629 ns」の最後の値
    loops=$(grep -oE 'SCH\([0-9]+:[^)]*\): tasklets [0-9]+, lcore [0-9]+\(t_pid: [0-9]+\), avg loop [0-9]+ ns' "${d}/mtl-sch-receiver.txt" 2>/dev/null |
        awk '{ split($1, a, /[(:]/); last[a[2]] = $(NF - 1) } END { for (k in last) printf "sch%s %s ns、", k, last[k] }' | sed 's/、$//')
    if [ -n "$busy" ]; then
        num_ok "$busy" "<= ${MTL_BUSY_LIMIT}" || { i3=FAIL; f3+=("MTL の cpu busy が最大 ${busy}（MTL が「忙しい」とみなす ${MTL_BUSY_LIMIT} を超えた）"); }
    else
        n3+=("MTL の cpu busy を取得できず（receiver.log に RX_VIDEO_SESSION の統計が無い）")
    fi
    if [ "${socks:-0}" -gt 0 ]; then
        [ "${drops:-x}" = 0 ] || { i3=FAIL; f3+=("受信部のソケットがパケットを捨てた（drops +${drops:-?}）"); }
    else
        n3+=("受信部の UDP ソケットを見つけられず（システム全体の RcvbufErrors だけで判断）")
    fi
    [ "${rcvbuf:-x}" = 0 ] || { i3=FAIL; f3+=("UDP の受信バッファあふれ（RcvbufErrors +${rcvbuf:-?}）"); }
    if [ -n "$thr_pct" ]; then
        num_ok "$thr_pct" "< 90" || { i3=FAIL; f3+=("受信部のスケジューラ以外のスレッドが 90% 以上（${thr_hi}）"); }
    else
        n3+=("受信部のスレッドごとの CPU を取得できず")
    fi
    num_ok "${CPU_CON:-x}" "< 90" || { i3=FAIL; f3+=("受け側が ${CPU_CON:-?}%"); }

    # --- 構成の結果 ---
    # T（ステップ1d）では、成立しなかった構成のうち VM の CPU が尽きていたもの（全体の使用率 T_SYS_FULL_PCT% 以上、
    # または steal T_STEAL_PCT% 以上）を「測定不能」とする。ビジーポーリングのスレッドが CPU を占有し、受信部の
    # 受信スレッド・受け側・送信のアプリのスレッドが CPU を得られない状態では、受信部の性能を測れていないため
    local res note="" cpufull=0 fails_txt=""
    if [ "$kind" = T ]; then
        num_ok "${CPU_SYS:-x}" ">= ${T_SYS_FULL_PCT}" && cpufull=1
        num_ok "${CPU_STEAL:-x}" ">= ${T_STEAL_PCT}" && cpufull=1
    fi
    [ "$i1" = PASS ] || fails_txt+="1. ${f1[*]} "
    [ "$i2" != FAIL ] || fails_txt+="2. $(join_ja "${n2[@]}") "
    [ "$i3" = PASS ] || fails_txt+="3. $(join_ja "${f3[@]}")"
    if [ "$i1" = PASS ] && [ "$i3" = PASS ] && [ "$i2" != FAIL ]; then
        res="成立"
    elif [ "$cpufull" -eq 1 ]; then
        res="測定不能"
        note="VM の CPU が足りない（全体 ${CPU_SYS:-?}%、steal ${CPU_STEAL:-?}%。4 vCPU に収まらない）。$( [ "$txok" -eq 1 ] || echo "送信も 59.94/s を出せていない。" )参考: ${fails_txt}"
    elif [ "$txok" -eq 0 ] && [ "$i1" = FAIL ]; then
        res="判定できず"; note="送信が 59.94/s を出せていない（送信側の不足のため、受信部の判定にならない）"
    else
        res="不成立"; note=$fails_txt
    fi
    SP_RES[$name]=$res; SP_NOTE[$name]=$note; SP_I1[$name]=$i1; SP_I2[$name]=$i2; SP_I3[$name]=$i3
    SP_TXOK[$name]=$txok; SP_NSCH[$name]=${nsch:-99}; SP_TXSCH[$name]=$txsch; SP_TXEXP[$name]=$txexp; SP_CPUFULL[$name]=$cpufull
    {
        echo "  結果: ${res}${note:+  ${note}}"
        echo "  1. レート・欠け・並び: ${i1}  $(join_ja "${rl[@]}")、音声 ${JA}"
        echo "  2. スケジューラの分散: ${i2}  映像が載ったスケジューラ ${nsch:-?} 個（MTL のログでも ${logn:-?} 個）、MTL の sch_cnt $(kv mtl.sch_cnt "$s")、lcore_cnt $(kv mtl.lcore_cnt "$s")、スレッド $(kv mtl.sch_threads "$s") 本${n2[*]:+。$(join_ja "${n2[@]}")}"
        for x in "${sl[@]}"; do echo "       ${x}"; done
        echo "       受信部の main スレッド（受信スレッド・監視はこれを引き継ぐ）の CPU: $(kv mtl.affinity_after_init "$s")（mtl_init の前は $(kv mtl.affinity_before_init "$s")）"
        echo "  3. 飽和: ${i3}  MTL の cpu busy 最大 ${busy:-?}（閾値 ${MTL_BUSY_LIMIT}。${busyl:-内訳なし}）、ソケットの drops +${drops:-?}（ソケット ${socks:-?} 個）、RcvbufErrors +${rcvbuf:-?}、スケジューラ以外で最も忙しいスレッド ${thr_hi:-?}、受け側 ${CPU_CON:-?}%"
        for x in "${f3[@]}"; do echo "       FAIL: ${x}"; done
        for x in "${n3[@]}"; do echo "       注意: ${x}"; done
        echo "       参考（判定に使わない）: スケジューラのスレッドの CPU（ビジーポーリングのため負荷が低くても 100% 前後）: ${schcpu:-?}"
        echo "       参考: スケジューラの 1 周の平均時間（MTL、最後の値）: ${loops:-?}"
        if [ "$kind" = T ]; then
            echo "       VM の CPU（測定不能の判断に使う）: 全体 ${CPU_SYS:-?}%（${NCPU} CPU。目安 ${T_SYS_FULL_PCT}%）、steal ${CPU_STEAL:-?}%（目安 ${T_STEAL_PCT}%）、受信部 ${CPU_RX:-?}%、送信 ${CPU_TX:-?}%"
        else
            echo "       参考: 全体の CPU ${CPU_SYS:-?}%（${NCPU} CPU）、受信部 ${CPU_RX:-?}%、送信 ${CPU_TX:-?}%、steal ${CPU_STEAL:-?}%"
        fi
        echo "  送信: $( [ "$txok" -eq 1 ] && echo "59.94/s を出せた" || echo "59.94/s を出せていない" )  $(join_ja "${txl[@]}")（送った枚数 ÷ ${txs:-?} 秒）、終了コード ${CASE_TX_RC}"
        echo "       送信のスケジューラ: 映像が載った sch ${txsch:-?} 個（帯域枠からの予想 ${txexp:-なし} 個）、スレッド ${txthr:-?} 本。$(grep -oE '系統[0-9]→sch [0-9-]+／[0-9]+ Mbps' "${d}/tx.log" 2>/dev/null | tr '\n' ' ')"
        echo "       送信側の MTL の統計（10 秒ごとの fps）: $(grep -oE 'TX_VIDEO_SESSION\([0-9]+,[0-9]+:[^)]*\): fps [0-9.]+' "${d}/mtl-stat-tx.txt" 2>/dev/null | sed 's/.*fps //' | tr '\n' ' ')"
        echo "       送信のスケジューラのスレッド: $(grep -E '^  sch [0-9]+: スレッド' "${d}/tx.log" 2>/dev/null | sed 's/^ *//' | tr '\n' ' ')"
    } >>"${d}/split-summary.txt"
    sed -n '4,$p' "${d}/split-summary.txt" | tee -a "$j"
    say "  ${kind}-${name}: ${res}${note:+  ${note}}"
}

S_RES=未実施; S_MIN=""; S_NOTE=""
# S 全体の判定と、成立した最小の構成（映像が載ったスケジューラの数が最も少ないもの）
split_overall() {
    local n best="" bestn=99 ok_any=0 split_ran=0 i2_bad=0 undecided=0
    for n in ${SP_NAMES[@]+"${SP_NAMES[@]}"}; do
        case "${SP_I2[$n]:-}" in PASS) split_ran=1 ;; FAIL) split_ran=1; i2_bad=1 ;; esac
        [ "${SP_RES[$n]:-}" = 判定できず ] && undecided=1
        if [ "${SP_RES[$n]:-}" = 成立 ]; then
            ok_any=1
            if [ "${SP_NSCH[$n]}" -lt "$bestn" ]; then bestn=${SP_NSCH[$n]}; best=$n; fi
        fi
    done
    S_MIN=$best
    if [ ${#SP_NAMES[@]} -eq 0 ]; then
        S_RES=未実施
    elif [ "$ok_any" -eq 1 ] && [ "$split_ran" -eq 1 ] && [ "$i2_bad" -eq 0 ]; then
        S_RES=PASS; S_NOTE="成立した最小の構成: ${best}（映像が載ったスケジューラ ${bestn} 個）"
    elif [ "$ok_any" -eq 0 ] && [ "$undecided" -eq 1 ]; then
        S_RES=判定できず; S_NOTE="送信が 59.94/s を出せなかった構成があり、成立した構成が無い"
    else
        S_RES=FAIL
        S_NOTE="$( [ "$ok_any" -eq 1 ] && echo "成立した最小の構成: ${best}。" )$( [ "$split_ran" -eq 0 ] && echo "分割した構成（2・4）を試していない。" )$( [ "$i2_bad" -eq 1 ] && echo "分割した構成でスケジューラが分散していない。" )$( [ "$ok_any" -eq 0 ] && echo "成立した構成が無い。" )"
    fi
}

T_RES=未実施; T_NOTE=""; T_TXSPLIT=未実施; T_TXNOTE=""
# T 全体の判定（ステップ1d）。最初の構成（既定 t1）で判定し、2 つ目以降は参考。
# あわせて、送信が 2 つのスケジューラに分かれたか（作業A の修正の確認）を全構成で見る
t_overall() {
    local n main bad=()
    main="${TP_NAMES[0]:-}"
    if [ -z "$main" ]; then T_RES=未実施; return; fi
    case "${SP_RES[$main]:-}" in
        成立) T_RES=PASS ;;
        判定できず) T_RES=判定できず ;;
        測定不能) T_RES=測定不能 ;;
        *) T_RES=FAIL ;;
    esac
    T_NOTE="主の構成 ${main}: ${SP_RES[$main]:-?}${SP_NOTE[$main]:+（${SP_NOTE[$main]}）}"
    T_TXSPLIT=PASS
    for n in "${TP_NAMES[@]}"; do
        if [ "${SP_TXSCH[$n]:-}" != 2 ]; then
            T_TXSPLIT=FAIL; bad+=("${n} は ${SP_TXSCH[$n]:-?} 個（予想 ${SP_TXEXP[$n]:-なし} 個）")
        fi
    done
    if [ "$T_TXSPLIT" = PASS ]; then
        T_TXNOTE="全構成で送信の映像 4 系統が 2 つのスケジューラに分かれた（帯域枠 1300、1080i の送信は 1 系統 647 Mbps）"
    else
        T_TXNOTE="送信が 2 つに分かれていない構成がある: $(join_ja "${bad[@]}")（tx.log の「送信のスケジューラ」の行）"
    fi
}

# --- U: 1080/59.94p、受信中の切り替え、拒否（ステップ1e）-----------------------------
declare -A U_RES U_NOTE
U_NAMES=()

# 送信が、送った系統のすべてで 59.94/s を出せたか。$1=試験のディレクトリ $2…=系統。U_TXOK・U_TXL に入れる
u_tx_rate() {
    local d="$1" k txs tf tr
    shift
    U_TXOK=1; U_TXL=()
    txs=$(kv tx.seconds "${d}/tx.log")
    for k in "$@"; do
        tf=$(kv "tx.video${k}.frames_sent" "${d}/tx.log"); [ -n "$tf" ] || tf=$(kv "tx.video${k}.fields" "${d}/tx.log")
        tr=$(awk -v f="${tf:-0}" -v t="${txs:-0}" 'BEGIN { if (t > 0) printf "%.3f", f / t; else print "?" }')
        U_TXL+=("系統${k} ${tr}/s")
        num_ok "$tr" ">= 59.94 * 0.97" || U_TXOK=0
    done
    [ "$CASE_TX_RC" = 0 ] || U_TXOK=0
}

# judge-switch.py を実行し、結果を U_OP（動作の不合格）・U_LOSS（欠け等の不合格）へ加える
u_judge() {
    local d="$1" what="$2" rc
    shift 2
    python3 "$JUDGE_U" "$@" 2>&1 | tee -a "${d}/judge.txt"
    rc=${PIPESTATUS[0]}
    case "$rc" in
        0) ;;
        2) U_LOSS+=("$what") ;;
        *) U_OP+=("$what") ;;
    esac
}

# 受信部と受け側の集計で、系統 $2 が 59.94/s で受信できたかを見る
u_rx() {
    local d="$1" k="$2" exp
    judge_rx_video "${d}/summary.txt" "$k" "$RUN_S" "${d}/judge.txt"
    [ "$JR" = PASS ] || U_LOSS+=("受信部 系統${k}")
    exp=$(kv "video${k}.expected_rate" "${d}/summary.txt")
    judge_con_video "${d}/consumer.txt" "$k" "${exp:-59.94}" "${d}/judge.txt"
    [ "$JC" = PASS ] || U_LOSS+=("受け側 系統${k}")
}

# 系統 $2 の受信セッションを作った回数が $3 であること（1＝操作の間も作り直していない）
u_sessions() {
    local got
    got=$(kv "video$2.sessions" "$1/summary.txt")
    [ "$got" = "$3" ] || U_OP+=("系統$2 の受信セッションを作った回数 ${got:-なし}（期待 $3）")
}

run_u() {
    local name="$1" kind="U-$1" k why="" res note=""
    local d="${OUT}/U-$1" RUN_S="$U_RUN_S"
    local CASE_RX_QUOTA=0 CASE_RX_LCORES=1 CASE_TX_CPUS="2,3" CASE_TX_QUOTA=2600 CASE_HISTORY=0
    local CASE_RX_EXTRA=() tx_ch=() con_ch steps=() ev_first="" ev_last="" sw="" n
    U_OP=(); U_LOSS=()
    RX_V=(); TX_V=()
    # 送信の帯域枠 2600: 59.94p は 1 系統 2589 Mbps なので 1 つのスケジューラに 1 系統（音声は 8）
    case "$name" in
        u1)
            why="59.94p 1 系統＋音声"
            RX_V[1]="${SAMPLES}/${P1_SDP}"; TX_V[1]="${RX_V[1]}"; tx_ch=(1); con_ch=1 ;;
        u2)
            why="59.94p 2 系統＋音声"
            RX_V[1]="${SAMPLES}/${P1_SDP}"; TX_V[1]="${RX_V[1]}"
            RX_V[2]="${SAMPLES}/${P2_SDP}"; TX_V[2]="${RX_V[2]}"; tx_ch=(1 2); con_ch=1,2 ;;
        u3)
            why="59.94i 2 系統＋音声。系統1 の素材を、送信側の系統 1→3→1→3 の順に切り替える（受信開始から 10・15・20 秒）"
            CASE_TX_QUOTA=1300   # 59.94i の送信は 1 系統 647 Mbps。2 系統ずつに分かれる
            for k in 1 2 3; do TX_V[$k]="${SAMPLES}/${VSDP[$k]}"; done
            RX_V[1]="${TX_V[1]}"; RX_V[2]="${TX_V[2]}"; tx_ch=(1 2 3); con_ch=1,2
            CASE_RX_EXTRA=(--switch-at "1:10:${TX_V[3]}" --switch-at "1:15:${TX_V[1]}" --switch-at "1:20:${TX_V[3]}")
            ev_first=10; ev_last=20 ;;
        u4)
            why="59.94p 2 系統（送信は系統1 だけ）＋59.94i 1 系統（系統3）＋Leave（系統4）＋音声。系統3・4 への操作がすべて拒否される"
            TX_V[1]="${SAMPLES}/${P1_SDP}"; TX_V[3]="${SAMPLES}/${VSDP[3]}"; tx_ch=(1 3); con_ch=1,2,3,4
            RX_V[1]="${TX_V[1]}"; RX_V[2]="${SAMPLES}/${P2_SDP}"; RX_V[3]="${TX_V[3]}"
            RX_V[4]="${SAMPLES}/${P1_SDP}"   # Leave なので系統1 と同じ素材を割り当てられる。有効に戻すと重複になる
            CASE_RX_EXTRA=(--video4-enabled off
                --switch-at "3:10:${SAMPLES}/${P1_SDP}" --switch-at "3:12:${SAMPLES}/${P3_SDP}"
                --switch-at "3:14:${SAMPLES}/ng-video-1080p2997.sdp"
                --switch-at "4:16:${SAMPLES}/${P2_SDP}" --switch-at "4:17.5:${SAMPLES}/${P3_SDP}"
                --switch-at "4:19:${SAMPLES}/ng-video-720p5994.sdp" --enable-at 4:20.5)
            steps=("10/3/duplicate/set_source/${P1_SDP}/active/${VSDP[3]}"
                "12/3/limit_1080p5994/set_source/${P3_SDP}/active/${VSDP[3]}"
                "14/3/sdp/set_source/ng-video-1080p2997.sdp/active/${VSDP[3]}"
                "16/4/duplicate/set_source/${P2_SDP}/disabled/${P1_SDP}"
                "17.5/4/limit_1080p5994/set_source/${P3_SDP}/disabled/${P1_SDP}"
                "19/4/sdp/set_source/ng-video-720p5994.sdp/disabled/${P1_SDP}"
                "20.5/4/duplicate/enable/${P1_SDP}/disabled/${P1_SDP}")
            ev_first=10; ev_last=20.5; CASE_HISTORY=1 ;;
        *) say "U_CASES の ${name} は飛ばします（u1〜u4）。"; return ;;
    esac
    U_NAMES+=("$name")
    hr
    say "${kind}: ${why}。${RUN_S} 秒"
    run_case "$kind" "" "$con_ch"
    : >"${d}/judge.txt"
    if [ "$CASE_RX_STARTED" -ne 1 ] || [ ! -s "${d}/summary.txt" ] || [ ! -s "${d}/consumer.txt" ]; then
        U_RES[$name]=FAIL; U_NOTE[$name]="受信部または受け側の集計が無い（${d}。receiver.log、tx.log を参照）"
        say "  ${kind}: FAIL（${U_NOTE[$name]}）"
        return
    fi
    u_tx_rate "$d" "${tx_ch[@]}"

    case "$name" in
        u1|u2)
            local JF_LINES=1080 JF_SIZE=5184000
            for k in "${tx_ch[@]}"; do u_rx "$d" "$k"; done
            u_judge "$d" "欠け" steady "$d" "$con_ch" 1080
            ;;
        u3)
            u_rx "$d" 2
            u_judge "$d" "系統2 の受信の継続" steady "$d" 2 540
            u_judge "$d" "系統1 の切り替え" switch "$d" 1 1,3,1,3
            u_sessions "$d" 2 1
            u_sessions "$d" 1 4
            [ "$(kv video1.switches "${d}/summary.txt")" = 3 ] ||
                U_OP+=("切り替えの記録 $(kv video1.switches "${d}/summary.txt") 件（期待 3）")
            local over=0 f c
            for n in 1 2 3; do
                f=$(kv "video1.switch${n}.first_ms" "${d}/summary.txt"); c=$(kv "video1.switch${n}.complete_ms" "${d}/summary.txt")
                sw+="${sw:+、}${n} 回目 ${f:-?}／${c:-?} ms"
                num_ok "$c" ">= 0" || U_OP+=("${n} 回目の切り替えの時間を測れていない")
                num_ok "$c" ">= 0 && x <= 1000" || over=1
            done
            sw="指示から最初の 1 枚／欠けのない最初の 1 枚まで: ${sw}（目標 1 秒以内。$( [ "$over" -eq 0 ] && echo "3 回とも以内" || echo "超えたものがある" )）"
            echo "  ${sw}" | tee -a "${d}/judge.txt"
            ;;
        u4)
            u_judge "$d" "拒否の記録と、その後の状態" reject "$d" "${steps[@]}"
            u_rx "$d" 3
            u_judge "$d" "系統3 の受信の継続" steady "$d" 3 540
            JF_LINES=1080 JF_SIZE=5184000 u_rx "$d" 1
            u_judge "$d" "系統1 の受信の継続" steady "$d" 1 1080
            for k in 1 2 3; do u_sessions "$d" "$k" 1; done
            u_sessions "$d" 4 0
            echo "  終了直前の状態 JSON（status-running.json）:" | tee -a "${d}/judge.txt"
            check_status "${d}/status-running.json" \
                "1:active:receiving:${P1_SDP}:${P1_PORT};2:active:-:${P2_SDP}:-;3:active:receiving:${VSDP[3]}:${VPORT[3]};4:disabled:disabled:${P1_SDP}:${P1_PORT}" |
                sed 's/^/  /' | tee -a "${d}/judge.txt"
            [ "${PIPESTATUS[0]}" -eq 0 ] || U_OP+=("終了直前の状態")
            ;;
    esac
    judge_audio "${d}/summary.txt" "${d}/consumer.txt" "${d}/judge.txt"
    [ "$JA" = PASS ] || U_LOSS+=("音声")

    # --- 結果 ---
    local cpufull=0 obs=1
    num_ok "${CPU_SYS:-x}" ">= ${T_SYS_FULL_PCT}" && cpufull=1
    num_ok "${CPU_STEAL:-x}" ">= ${T_STEAL_PCT}" && cpufull=1
    # 操作は送信の間（前後に 1 秒以上の余裕）に行われたか
    if [ -n "$ev_first" ]; then
        num_ok "$CASE_TX_DELAY" "+ 2 <= ${ev_first}" && num_ok "$CASE_TX_DELAY" "+ ${RUN_S} - 4 >= ${ev_last}" || obs=0
    fi
    if [ "$obs" -eq 0 ]; then
        res=観測できず
        note="操作の予定（受信開始から ${ev_first}〜${ev_last} 秒）が送信の時間に収まっていない（送信の開始は受信開始の ${CASE_TX_DELAY:-?} 秒後）"
    elif [ ${#U_OP[@]} -gt 0 ] && { [ "$name" = u4 ] || [ "$U_TXOK" -eq 1 ]; }; then
        res=FAIL; note="$(join_ja "${U_OP[@]}" ${U_LOSS[@]+"${U_LOSS[@]}"})"
    elif [ ${#U_OP[@]} -eq 0 ] && [ ${#U_LOSS[@]} -eq 0 ]; then
        res=PASS
    else
        note="$(join_ja ${U_OP[@]+"${U_OP[@]}"} ${U_LOSS[@]+"${U_LOSS[@]}"})"
        if [ "$U_TXOK" -eq 0 ]; then
            res=判定できず; note="送信が 59.94/s を出せていない（送信側の不足のため、受信部の判定にならない）。参考: ${note}"
        elif [ "$cpufull" -eq 1 ]; then
            res=測定不能; note="VM の CPU が足りない。参考: ${note}"
        else
            res=FAIL
        fi
    fi
    U_RES[$name]=$res; U_NOTE[$name]=$note
    {
        echo "${name}: ${res}${note:+  ${note}}"
        echo "  内容: ${why}"
        for k in "${tx_ch[@]}"; do
            [ "$name" = u3 ] && [ "$k" != 2 ] && continue
            echo "  系統${k}: $(kv "video${k}.rate_fps" "${d}/summary.txt")/s、$(kv "video${k}.field_lines_max" "${d}/summary.txt") ライン、欠け $(kv "video${k}.incomplete" "${d}/summary.txt")/$(kv "video${k}.fields" "${d}/summary.txt")、損失 $(kv "video${k}.mtl.a.lost" "${d}/summary.txt")、帯域枠 $(kv "video${k}.mtl.quota_mbs" "${d}/summary.txt") Mbps"
        done
        [ -n "$sw" ] && echo "  ${sw}"
        echo "  送信: $( [ "$U_TXOK" -eq 1 ] && echo "59.94/s を出せた" || echo "59.94/s を出せていない" )  $(join_ja "${U_TXL[@]}")、映像が載った sch $(kv tx.sch_video_count "${d}/tx.log") 個、終了コード ${CASE_TX_RC}"
        echo "  CPU: 全体 ${CPU_SYS:-?}%（${NCPU} CPU）、steal ${CPU_STEAL:-?}%、受信部 ${CPU_RX:-?}%、送信 ${CPU_TX:-?}%、受け側 ${CPU_CON:-?}%"
    } >"${d}/u-summary.txt"
    say "  ${kind}: ${res}${note:+  ${note}}"
}

U_SKIP=""
C1=未実施; C6=未実施; F_C2=未実施; F_C3=未実施; F_C4=未実施; B_C5=未実施; F_WHY3=""; F_WHY4=""
F_NOTE=""; B_NOTE=""; FN_USED=""
for sc in $SCENARIOS; do
    case "$sc" in
        P)
            for n in $STAGES; do
                case "$n" in 1|2|3|4) run_stage "$n" ;; *) say "STAGES の ${n} は飛ばします（1〜4）。" ;; esac
            done
            ;;
        F)
            if [ "$FAULT_N" = auto ]; then
                if [ -n "$LAST_P" ]; then
                    FN_USED=$MAX_OK
                    if [ "$FN_USED" -lt 2 ]; then
                        FN_USED=2
                        say "注意: P で 2 系統以上が成立しなかったため、F は 2 系統で行います（性能の不足による欠けを含みうる）。"
                    fi
                else
                    FN_USED=4
                fi
            else
                FN_USED=$FAULT_N
            fi
            if [ "$STOP_CH" -gt "$FN_USED" ]; then
                say "F: STOP_CH=${STOP_CH} が系統数 ${FN_USED} を超えるため飛ばします。"
            else
                run_fault "$FN_USED"
            fi
            ;;
        B) run_badsdp ;;
        S)
            if [ -n "$PLANS" ]; then
                S_PLANS="$PLANS"; AUTO_PLANS=0
            else
                S_PLANS=$(auto_plans); AUTO_PLANS=1
            fi
            hr
            say "S: 試す構成（名前:受信部の帯域枠:受信部の lcore:送信の CPU:送信の帯域枠）: ${S_PLANS:-なし}$( [ "$AUTO_PLANS" -eq 1 ] && echo "（SPLITS と CPU ${NCPU} 個から自動）" )"
            for pl in $S_PLANS; do
                IFS=: read -r p_name p_rq p_rl p_tc p_tq <<<"$pl"
                if [ -z "${p_name:-}" ] || [ -z "${p_rl:-}" ] || [ -z "${p_tc:-}" ] ||
                    ! [[ "${p_rq:-x}" =~ ^[0-9]+$ ]] || ! [[ "${p_tq:-x}" =~ ^[0-9]+$ ]]; then
                    say "S: 構成「${pl}」の形式が不正なため飛ばします（名前:受信部の帯域枠:受信部の lcore:送信の CPU:送信の帯域枠）。"
                    continue
                fi
                run_split "$p_name" "$p_rq" "$p_rl" "$p_tc" "$p_tq" S
            done
            split_overall
            ;;
        T)
            hr
            if [ "$NCPU" -lt 4 ]; then
                say "T: CPU が ${NCPU} 個のため実行しません（t1・t2 は CPU 0〜3 を使う）。"
                T_RES=実施できず; T_NOTE="CPU ${NCPU} 個（4 個必要）"
            else
                [ "$NCPU" -gt 4 ] &&
                    say "注意: CPU が ${NCPU} 個あります。T は CPU 0〜3 を指定しますが、受信部のスケジューラ以外のスレッドは他の CPU でも動くため、4 vCPU の結果とは言えません。"
                T_LIST=""; AUTO_PLANS=1
                for pl in $T_PLANS; do
                    sp=$(t_plan_spec "$pl")
                    if [ -z "$sp" ]; then
                        say "T: 構成「${pl}」は不明なため飛ばします（t1・t2・t2x か、名前:受信部の帯域枠:受信部の lcore:送信の CPU:送信の帯域枠）。"
                        continue
                    fi
                    [ "$sp" = "$pl" ] && AUTO_PLANS=0   # 直接指定した構成があれば、スケジューラの数と lcore の数の一致は求めない
                    T_LIST+="${sp} "
                done
                say "T: 試す構成（名前:受信部の帯域枠:受信部の lcore:送信の CPU:送信の帯域枠）: ${T_LIST:-なし}（最初の構成で判定し、他は参考）"
                for pl in $T_LIST; do
                    IFS=: read -r p_name p_rq p_rl p_tc p_tq <<<"$pl"
                    if [ -z "${p_name:-}" ] || [ -z "${p_rl:-}" ] || [ -z "${p_tc:-}" ] ||
                        ! [[ "${p_rq:-x}" =~ ^[0-9]+$ ]] || ! [[ "${p_tq:-x}" =~ ^[0-9]+$ ]]; then
                        say "T: 構成「${pl}」の形式が不正なため飛ばします。"
                        continue
                    fi
                    run_split "$p_name" "$p_rq" "$p_rl" "$p_tc" "$p_tq" T
                done
                t_overall
            fi
            ;;
        U)
            hr
            if [ "$NCPU" -lt 4 ] || [ "$HAVE_PY" -ne 1 ]; then
                U_SKIP="CPU ${NCPU} 個（4 個必要）、python3 $( [ "$HAVE_PY" -eq 1 ] && echo あり || echo "なし（判定に必要）" )"
                say "U: 実行しません。${U_SKIP}"
            else
                for n in $U_CASES; do run_u "$n"; done
            fi
            ;;
        *) say "不明な試験 ${sc} は飛ばします。" ;;
    esac
done

# 確認1・確認6 は P で最後に（最も多い系統数で）動いた段の結果から
if [ -n "$LAST_P" ]; then
    hr
    say "確認1: 系統番号の一貫性（P${LAST_P}）"
    check_channels "$LAST_P"
    C6=PASS
    for k in $(seq 1 "$LAST_P"); do
        judge_con_video "${OUT}/P${LAST_P}/consumer.txt" "$k" 59.94 /dev/null >/dev/null
        [ "$JC_SEQ" = PASS ] || C6=FAIL
    done
fi

cleanup  # hugepages と共有メモリをここで戻す（EXIT でも呼ばれる）。メモリの記録もここで止める
mem_summary "${OUT}/memory.csv" >"${OUT}/memory-summary.txt" 2>/dev/null
rm -f "${OUT}/.phase"
HAS_1B=0
for sc in $SCENARIOS; do case "$sc" in P|F|B) HAS_1B=1 ;; esac; done

# -----------------------------------------------------------------------------
# 7) 判定のまとめ
# -----------------------------------------------------------------------------
{
  if [ "$HAS_1B" -eq 1 ]; then
    hr
    say " 判定（ステップ1b の確認項目）"
    hr
    say "単体試験（SDP、操作の受け付け、共有メモリ）           : ${RESULT[UNIT]}  ${REASON[UNIT]}"
    say "確認1 系統番号の一貫性（設定・ログ・統計・共有メモリ）: ${C1}  P${LAST_P:-?} の結果（${OUT}/P${LAST_P:-?}/channels.txt）"
    say "確認2 1 系統の送信停止で他の系統が受信を続ける        : ${F_C2}  ${F_NOTE}"
    say "確認3 停止した系統を約 200ms で「保持不可」と判断     : ${F_C3}  受け側（FR-CMP-12、AC-CMP-08）${F_WHY3:+  観測できなかった理由: ${F_WHY3}}"
    say "確認4 同じ操作で約 1 秒後に「信号なし」               : ${F_C4}  受信部の状態表示（FR-GUI-11）${F_WHY4:+  観測できなかった理由: ${F_WHY4}}"
    say "確認5 不正な SDP が 1 つあっても他の系統は起動        : ${B_C5}  ${B_NOTE}"
    say "確認6 第1／第2が交互・rtp_timestamp が単調増加        : ${C6}  受け側で全系統（P${LAST_P:-?}）"
    hr
    say " 性能（VM のループバック、kernel socket。4 系統が成立しなくても実装の誤りではない）"
    for n in $STAGES; do
        [ -n "${STAGE_RES[$n]:-}" ] || continue
        say "  映像 ${n} 系統＋音声: ${STAGE_RES[$n]}  ${STAGE_NOTE[$n]}"
        [ -s "${OUT}/P${n}/cpu.txt" ] &&
            say "      CPU（$(kv window_s "${OUT}/P${n}/cpu.txt") 秒間）: 受信部 $(kv cpu.receiver_pct "${OUT}/P${n}/cpu.txt")%、送信 $(kv cpu.tx_pct "${OUT}/P${n}/cpu.txt")%、受け側 $(kv cpu.consumer_pct "${OUT}/P${n}/cpu.txt")%、全体 $(kv cpu.system_busy_pct "${OUT}/P${n}/cpu.txt")%（${NCPU} CPU）、steal $(kv cpu.steal_pct "${OUT}/P${n}/cpu.txt")%"
        [ -s "${OUT}/P${n}/cpu-threads.txt" ] &&
            say "      受信部で最も忙しいスレッド: $(sed -n '2p' "${OUT}/P${n}/cpu-threads.txt" | sed 's/^ *//')"
        say "      MTL のスケジューラ: $(sch_summary "${OUT}/P${n}/mtl-sch-receiver.txt")"
        for k in $(seq 1 "$n"); do
            s="${OUT}/P${n}/summary.txt"
            [ -s "$s" ] || continue
            say "      系統${k}: $(kv "video${k}.rate_fps" "$s")/s、欠け $(kv "video${k}.incomplete" "$s")/$(kv "video${k}.fields" "$s")、パケット損失 $(kv "video${k}.mtl.a.lost" "$s")、MTL の取り出し失敗 $(kv "video${k}.mtl.slot_get_frame_fail" "$s")、複写 平均 $(kv "video${k}.ipc.copy_ms_avg" "$s") ms／最大 $(kv "video${k}.ipc.copy_ms_max" "$s") ms"
        done
    done
    say "  成立した最大の系統数: ${MAX_OK}（STAGES=\"${STAGES}\"）"
    hr
    say "各試験の詳細: ${OUT}/{P*,F,B}/judge.txt、receiver.log、tx.log、consumer.log、consumer-events.txt、summary.txt、consumer.txt、status*.json、stats.jsonl、cpu.txt"
  else
    hr
    say "単体試験（SDP、操作の受け付け、共有メモリ）: ${RESULT[UNIT]}  ${REASON[UNIT]}"
  fi
  if [ ${#SP_NAMES[@]} -gt 0 ]; then
    hr
    say " ステップ1c: MTL のスケジューラの分割（映像 4 系統＋音声、各 ${SPLIT_RUN_S} 秒、VM のループバック、kernel socket）"
    hr
    say "見る 3 点: 1. 4 系統とも 59.940/s（欠け 1% 以下、並びの乱れなし） 2. スケジューラが複数作られ系統が分散"
    say "           3. 飽和なし（MTL の cpu busy ≤ ${MTL_BUSY_LIMIT}、カーネルのソケットの drops・RcvbufErrors が 0、スケジューラ"
    say "              以外のスレッドと受け側が 90% 未満）。スケジューラのスレッドの CPU 使用率はビジーポーリングのため判定に使わない"
    for n in "${SP_NAMES[@]}"; do
        say ""
        cat "${OUT}/S-${n}/split-summary.txt" 2>/dev/null
    done
    say ""
    say "S の判定: ${S_RES}  ${S_NOTE}"
    say "  構成ごと: $(for n in "${SP_NAMES[@]}"; do printf '%s=%s（1:%s 2:%s 3:%s 送信:%s） ' "$n" "${SP_RES[$n]}" "${SP_I1[$n]}" "${SP_I2[$n]}" "${SP_I3[$n]}" "$( [ "${SP_TXOK[$n]}" = 1 ] && echo OK || echo 不足 )"; done)"
    say "各構成の詳細: ${OUT}/S-*/judge.txt、split-summary.txt、receiver.log、mtl-sch-receiver.txt、mtl-stat-receiver.txt、udp.txt、cpu-threads.txt、tx.log、mtl-sch-tx.txt"
  fi
  if [ ${#TP_NAMES[@]} -gt 0 ] || [ "$T_RES" != 未実施 ]; then
    hr
    say " ステップ1d: 送信を 2 スケジューラに分けて、映像 4 系統＋音声を 59.940/s で受ける（各 ${SPLIT_RUN_S} 秒、4 vCPU）"
    hr
    say "見る 3 点はステップ1c と同じ: 1. 4 系統とも 59.940/s（±2%、欠け 1% 以下、並びの乱れなし） 2. スケジューラの分散"
    say "  （受信部の帯域枠が MTL の既定の構成は対象外） 3. 飽和なし（MTL の cpu busy ≤ ${MTL_BUSY_LIMIT}、ソケットの drops・RcvbufErrors 0、"
    say "  スケジューラ以外のスレッドと受け側が 90% 未満。スケジューラのスレッドの CPU 使用率は判定に使わない）"
    say "  送信が 59.94/s 未満なら「判定できず」、成立せず VM の CPU が尽きていれば（全体 ${T_SYS_FULL_PCT}% 以上か steal ${T_STEAL_PCT}% 以上）「測定不能」"
    for n in ${TP_NAMES[@]+"${TP_NAMES[@]}"}; do
        say ""
        cat "${OUT}/T-${n}/split-summary.txt" 2>/dev/null
    done
    say ""
    say "T の判定: ${T_RES}  ${T_NOTE}"
    say "作業A（送信が 2 つのスケジューラに分かれる）: ${T_TXSPLIT}  ${T_TXNOTE}"
    [ ${#TP_NAMES[@]} -gt 0 ] &&
        say "  構成ごと: $(for n in "${TP_NAMES[@]}"; do printf '%s=%s（1:%s 2:%s 3:%s 送信:%s、送信の sch %s 個） ' "$n" "${SP_RES[$n]}" "${SP_I1[$n]}" "${SP_I2[$n]}" "${SP_I3[$n]}" "$( [ "${SP_TXOK[$n]}" = 1 ] && echo OK || echo 不足 )" "${SP_TXSCH[$n]:-?}"; done)"
    say "各構成の詳細: ${OUT}/T-*/judge.txt、split-summary.txt、receiver.log、tx.log、mtl-sch-tx.txt、mtl-stat-*.txt、udp.txt、cpu.txt、cpu-threads.txt"
  fi
  if [ ${#U_NAMES[@]} -gt 0 ] || [ -n "$U_SKIP" ]; then
    hr
    say " ステップ1e: 1080/59.94p の受信、受信中の切り替え、重複と本数の拒否（各 ${U_RUN_S} 秒、VM のループバック、kernel socket）"
    hr
    [ -n "$U_SKIP" ] && say "U の判定: 実施できず  ${U_SKIP}"
    for n in ${U_NAMES[@]+"${U_NAMES[@]}"}; do
        if [ -s "${OUT}/U-${n}/u-summary.txt" ]; then cat "${OUT}/U-${n}/u-summary.txt"; else say "${n}: ${U_RES[$n]}  ${U_NOTE[$n]}"; fi
        say ""
    done
    [ ${#U_NAMES[@]} -gt 0 ] && say "U の判定: $(for n in "${U_NAMES[@]}"; do printf '%s=%s ' "$n" "${U_RES[$n]}"; done)"
    say "各試験の詳細: ${OUT}/U-*/judge.txt、receiver.log、summary.txt、consumer-fields.csv、status-history.jsonl（u4）、tx.log、timeline.txt"
  fi
    hr
    say " hugepages と通常のメモリ（段階ごと。${OUT}/memory.csv を 1 秒ごとに記録）"
    hr
    cat "${OUT}/memory-summary.txt" 2>/dev/null
} | tee "${OUT}/report.txt"

say "保存先: ${OUT}"

FAILS=0
for x in "${RESULT[UNIT]}" "$C1" "$F_C2" "$F_C3" "$F_C4" "$B_C5" "$C6" "$S_RES" "$T_RES" "$T_TXSPLIT" \
    ${U_RES[@]+"${U_RES[@]}"} ${U_SKIP:+実施できず}; do
    case "$x" in FAIL|観測できず|判定できず|測定不能|実施できず) FAILS=$((FAILS + 1)) ;; esac
done
[ "$FAILS" -eq 0 ] && exit 0 || exit 1
