#!/usr/bin/env bash
# =============================================================================
# hugepages.sh ― hugepages（2MiB）を確保してよいかの判定（NFR-DEP-12）と、一時確保・復元
#
# 検証スクリプト（run-*-loopback.sh）が共通で使う。判定はこのファイルの hp_judge だけで行う。
# 直接実行すると、判定だけを行う（読み取りのみ。何も変更しない）:
#   bash setup/mtl-loopback/hugepages.sh [--vm] [必要な空きページ数（既定 1024 = 2GiB）]
#   終了コード: 0=確保してよい / 3=条件を満たさない、または判定できない
#
# 条件（どれか 1 つでも満たさなければ、確保せずに中止する。減らして続行することはしない）:
#                                        実機（既定）   検証用 VM（明示したときだけ）
#   確保後の hugepages ÷ MemTotal        20% 以下       30% 以下
#   確保後の hugepages                   4,096 MiB 以下 4,096 MiB 以下
#   確保後の MemAvailable                4,096 MiB 以上 2,048 MiB 以上
#
# 環境変数:
#   HP_PROFILE     real（既定。実機の条件＝NFR-DEP-12）か vm（検証用 VM の条件）
#   HUGEPAGES_2M   必要な 2MiB ページの空き（既定 1024 = 2GiB。空きがこれ未満なら差を増やす）
#   以前の HP_MAX_PCT・MEM_RESERVE_MB は廃止した（指定されていれば中止する）
#
# 空きが足りていて増やす必要が無い場合も、今の状態が条件を満たさなければ中止する。
# 試験: bash setup/mtl-loopback/test-hugepages.sh（root も Linux も不要）
# =============================================================================

HP_MAX_PCT_SET="${HP_MAX_PCT:-}"   # 廃止した変数が渡されたか（下で条件の値として使う前に控える）
HP_DIR="/sys/kernel/mm/hugepages/hugepages-2048kB"
HP_NR="${HP_DIR}/nr_hugepages"
HP_MEMINFO="/proc/meminfo"
HP_PROFILE="${HP_PROFILE:-real}"
HUGEPAGES_2M="${HUGEPAGES_2M:-1024}"
HP_ORIG=""      # 変更前の値（変更したときだけ入る）
HP_CHANGED=0
HP_ADD=0        # 増やすページ数
HP_NEW_NR=0     # 確保後の nr_hugepages
HP_WHY=""       # 満たさなかった理由

hp_free_pages() { cat "${HP_DIR}/free_hugepages" 2>/dev/null; }
hp_is_num() { [[ "$1" =~ ^(0|[1-9][0-9]{0,11})$ ]]; }

# 指定を確かめ、条件の値（HP_MAX_PCT・HP_MAX_MB・HP_MIN_AVAIL_MB）を決める。不正なら 1 を返す
hp_config() {
    HP_WHY=""
    if [ -n "${HP_MAX_PCT_SET:-}" ] || [ -n "${MEM_RESERVE_MB:-}" ]; then
        HP_WHY="HP_MAX_PCT・MEM_RESERVE_MB は廃止しました。検証用 VM では HP_PROFILE=vm を指定してください。"
        return 1
    fi
    case "$HP_PROFILE" in
        real) HP_LABEL="実機（NFR-DEP-12）"; HP_MAX_PCT=20; HP_MAX_MB=4096; HP_MIN_AVAIL_MB=4096 ;;
        vm)   HP_LABEL="検証用 VM";          HP_MAX_PCT=30; HP_MAX_MB=4096; HP_MIN_AVAIL_MB=2048 ;;
        *)    HP_WHY="HP_PROFILE（${HP_PROFILE}）は real か vm にしてください。"; return 1 ;;
    esac
    if ! [[ "$HUGEPAGES_2M" =~ ^[1-9][0-9]{0,6}$ ]]; then
        HP_WHY="HUGEPAGES_2M（${HUGEPAGES_2M}）は 1〜9999999 の整数にしてください。"
        return 1
    fi
}

# 判定（計算だけ。何も読まず、何も変えない）。根拠を表示し、すべて満たせば 0、満たさなければ 1 を返す
#   $1=MemTotal（kB） $2=MemAvailable（kB） $3=今の nr_hugepages $4=今の free_hugepages
hp_judge() {
    local total="$1" avail="$2" nr="$3" free="$4" v after left a b c
    HP_WHY=""; HP_ADD=0; HP_NEW_NR=0
    for v in "$total" "$avail" "$nr" "$free"; do
        if ! hp_is_num "$v"; then
            HP_WHY="メモリか hugepages の値を読めないため判定できません（MemTotal=${total:-なし} MemAvailable=${avail:-なし} nr=${nr:-なし} free=${free:-なし}）。"
            printf '%s\n' "hugepages の判定: ${HP_WHY}"
            return 1
        fi
    done
    HP_ADD=$(( HUGEPAGES_2M - free )); [ "$HP_ADD" -ge 0 ] || HP_ADD=0
    HP_NEW_NR=$(( nr + HP_ADD ))
    after=$(( HP_NEW_NR * 2048 )); left=$(( avail - HP_ADD * 2048 ))   # kB（端数を落とさずに比べる）
    a=NG; b=NG; c=NG
    [ $(( after * 100 )) -le $(( total * HP_MAX_PCT )) ] && a=OK
    [ "$after" -le $(( HP_MAX_MB * 1024 )) ] && b=OK
    [ "$left" -ge $(( HP_MIN_AVAIL_MB * 1024 )) ] && c=OK
    [ "$a" = OK ] || HP_WHY+="確保後の hugepages $(( after / 1024 )) MiB が、MemTotal $(( total / 1024 )) MiB の ${HP_MAX_PCT}%（$(( total * HP_MAX_PCT / 100 / 1024 )) MiB）を超える。"
    [ "$b" = OK ] || HP_WHY+="確保後の hugepages $(( after / 1024 )) MiB が、上限 ${HP_MAX_MB} MiB を超える。"
    [ "$c" = OK ] || HP_WHY+="確保後の MemAvailable $(( left / 1024 )) MiB が、下限 ${HP_MIN_AVAIL_MB} MiB を下回る。"
    printf '%s\n' \
        "hugepages（2MiB）の判定（条件: ${HP_LABEL}）" \
        "  今の値: nr=${nr} free=${free}、MemTotal $(( total / 1024 )) MiB、MemAvailable $(( avail / 1024 )) MiB" \
        "  必要な空き ${HUGEPAGES_2M} ページ → 増やす量 ${HP_ADD} ページ（$(( HP_ADD * 2 )) MiB）、確保後の nr=${HP_NEW_NR}" \
        "  ${a}  確保後の hugepages $(( after / 1024 )) MiB ≦ MemTotal の ${HP_MAX_PCT}%（$(( total * HP_MAX_PCT / 100 / 1024 )) MiB）" \
        "  ${b}  確保後の hugepages $(( after / 1024 )) MiB ≦ ${HP_MAX_MB} MiB" \
        "  ${c}  確保後の MemAvailable $(( left / 1024 )) MiB ≧ ${HP_MIN_AVAIL_MB} MiB"
    [ -z "$HP_WHY" ]
}

# 指定を確かめ、今の値を読んで判定する（読み取りのみ）
hp_check() {
    if ! hp_config; then
        printf '%s\n' "hugepages の判定: ${HP_WHY}"
        return 1
    fi
    hp_judge "$(awk '$1 == "MemTotal:" { print $2 }' "$HP_MEMINFO" 2>/dev/null)" \
        "$(awk '$1 == "MemAvailable:" { print $2 }' "$HP_MEMINFO" 2>/dev/null)" \
        "$(cat "$HP_NR" 2>/dev/null)" "$(hp_free_pages)"
}

# hp_check を満たさなければ理由を出して 1 を返す（呼び出し側は中止する）
hp_require() {
    hp_check && return 0
    printf '%s\n' "" "中止: hugepages を確保しません。${HP_WHY}" "  hugepages は変更していません。"
    return 1
}

# 判定してから一時確保する（足りていれば何もしない）。$1=元の値を残すファイル
# 失敗したら 1 を返す。変更した後の失敗は、hp_restore（呼び出し側の EXIT）で元に戻る
hp_reserve() {
    local got
    hp_require || return 1
    if [ "$HP_ADD" -eq 0 ]; then
        printf '%s\n' "  空きが足りているため変更しません。"
        return 0
    fi
    HP_ORIG=$(cat "$HP_NR")
    printf '%s\n' "$HP_ORIG" >"$1" || { printf '%s\n' "中止: ${1} に書けません。hugepages は変更していません。"; return 1; }
    printf '%s\n' "  一時的に nr_hugepages を ${HP_ORIG} → ${HP_NEW_NR} にします（終了時に ${HP_ORIG} へ戻します）。" \
        "  ※ 万一戻らなかった場合: echo ${HP_ORIG} | sudo tee ${HP_NR}"
    HP_CHANGED=1
    if ! printf '%s\n' "$HP_NEW_NR" >"$HP_NR"; then
        printf '%s\n' "中止: nr_hugepages に書けませんでした。"
        return 1
    fi
    got=$(hp_free_pages)
    printf '%s\n' "  確保後: nr=$(cat "$HP_NR") free=${got}"
    # カーネルが一部しか確保できなかった（断片化等）場合も、減らした量で続行しない
    if ! hp_is_num "$got" || [ "$got" -lt "$HUGEPAGES_2M" ]; then
        printf '%s\n' "中止: hugepages の空きが ${got:-不明} ページしか得られませんでした（必要 ${HUGEPAGES_2M}。メモリの断片化の可能性）。減らした量では続行しません。元の値 ${HP_ORIG} に戻します。"
        return 1
    fi
}

# 変更していれば元の値へ戻す（呼び出し側の EXIT で必ず呼ぶ。何度呼んでもよい）
hp_restore() {
    [ "$HP_CHANGED" -eq 1 ] && [ -n "$HP_ORIG" ] || return 0
    if printf '%s\n' "$HP_ORIG" >"$HP_NR" 2>/dev/null; then
        printf '%s\n' "hugepages（2MiB）を元の値 ${HP_ORIG} に戻しました（現在 $(cat "$HP_NR" 2>/dev/null)）。"
    else
        printf '%s\n' "警告: hugepages を元の値に戻せませんでした。次のコマンドで戻してください:" \
            "  echo ${HP_ORIG} | sudo tee ${HP_NR}"
    fi
    HP_CHANGED=0
}

# 直接実行したときだけ、判定して終わる
if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    set -u
    while [ $# -gt 0 ]; do
        case "$1" in
            --vm) HP_PROFILE=vm ;;
            -h|--help) sed -n '2,/^# ====*$/p' "$0"; exit 0 ;;
            -*) echo "不明な引数: $1" >&2; exit 3 ;;
            *) HUGEPAGES_2M="$1" ;;
        esac
        shift
    done
    if hp_require; then echo "確保してよい（このコマンドは確保しません）。"; exit 0; fi
    exit 3
fi
