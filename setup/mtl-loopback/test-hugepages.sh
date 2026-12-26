#!/usr/bin/env bash
# =============================================================================
# test-hugepages.sh ― hugepages.sh（判定・一時確保・復元）の試験
#
# 実行方法: bash setup/mtl-loopback/test-hugepages.sh
# サンプル値と一時ディレクトリの偽のファイルだけを使う。root も Linux も不要で、実際の hugepages には触れない。
# 終了コード: 0=すべて PASS / 1=FAIL あり
# =============================================================================
set -u
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
unset HP_PROFILE HUGEPAGES_2M HP_MAX_PCT MEM_RESERVE_MB
TMP="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMP"' EXIT
NG=0; N=0
result() { # $1=名前 $2=0 なら PASS $3=失敗時の表示
    N=$(( N + 1 ))
    if [ "$2" -eq 0 ]; then echo "PASS $1"; else echo "FAIL $1"; printf '%s\n' "$3" | sed 's/^/       /'; NG=$(( NG + 1 )); fi
}

# --- 1) 判定（計算）。値は MiB で書く ---
judge() { # 名前 期待(OK|NG) 条件 必要ページ MemTotal MemAvailable nr free 理由に含まれる語（NG のとき）
    local out rc
    out=$( HP_PROFILE="$3"; HUGEPAGES_2M="$4"; . "$DIR/hugepages.sh"
           hp_config && hp_judge "$5" "$6" "$7" "$8"; rc=$?; echo "WHY:${HP_WHY}"; exit "$rc" )
    rc=$?
    if [ "$2" = OK ]; then [ "$rc" -eq 0 ]; else [ "$rc" -eq 1 ] && printf '%s\n' "$out" | grep '^WHY:' | grep -q -- "$9"; fi
    result "判定 $2: $1" $? "$out"
}
M=1024
judge "実機 32GB 相当、2GiB"                       OK real 1024 $((31700*M)) $((30000*M)) 0 0 ""
judge "実機 確保後がちょうど 20%"                  OK real 1024 $((10240*M)) $((9000*M)) 0 0 ""
judge "実機 MemTotal が 1kB 足りず 20% を超える"   NG real 1024 $((10240*M-1)) $((9000*M)) 0 0 "20%"
judge "実機 確保後がちょうど 4,096 MiB"            OK real 2048 $((31700*M)) $((30000*M)) 0 0 ""
judge "実機 4,098 MiB（20% 以内でも不合格）"       NG real 2049 $((31700*M)) $((30000*M)) 0 0 "上限 4096 MiB"
judge "実機 MemAvailable がちょうど 4,096 MiB 残る" OK real 1024 $((31700*M)) $((6144*M)) 0 0 ""
judge "実機 MemAvailable が 1kB 足りない"          NG real 1024 $((31700*M)) $((6144*M-1)) 0 0 "下限 4096 MiB"
judge "実機の条件に付録F-9 の値（27.6%）"          NG real 1024 $((7422*M)) $((6500*M)) 0 0 "20%"
judge "VM の条件に付録F-9 の値（明示したとき）"    OK vm   1024 $((7422*M)) $((6500*M)) 0 0 ""
judge "VM 30% を超える"                            NG vm   1200 $((7422*M)) $((7000*M)) 0 0 "30%"
judge "VM MemAvailable が 2,048 MiB を下回る"      NG vm   1024 $((7422*M)) $((4095*M)) 0 0 "下限 2048 MiB"
judge "既にある分も数える（1500＋1024 ページ）"    NG real 1024 $((31700*M)) $((30000*M)) 1500 0 "上限 4096 MiB"
judge "空きの差だけ増やす（nr 1024・free 600）"    OK real 1024 $((31700*M)) $((8000*M)) 1024 600 ""
judge "空きは足りるが今の状態が条件外"             NG real 1024 $((7422*M)) $((5000*M)) 1024 1024 "20%"
judge "MemAvailable を読めない"                    NG real 1024 $((31700*M)) "" 0 0 "判定できません"
judge "free を読めない"                            NG real 1024 $((31700*M)) $((30000*M)) 0 "" "判定できません"
judge "条件の名前が不正"                           NG foo  1024 $((31700*M)) $((30000*M)) 0 0 "real か vm"
judge "ページ数が不正（abc）"                      NG real abc  $((31700*M)) $((30000*M)) 0 0 "整数"
judge "ページ数が不正（0）"                        NG real 0    $((31700*M)) $((30000*M)) 0 0 "整数"

# --- 2) 指定のしかた ---
( . "$DIR/hugepages.sh"; hp_config; [ "$HP_MAX_PCT/$HP_MAX_MB/$HP_MIN_AVAIL_MB/$HUGEPAGES_2M" = 20/4096/4096/1024 ] )
result "指定なしなら実機の条件（20%・4,096・4,096 MiB）" $? ""
( export HP_MAX_PCT=30; . "$DIR/hugepages.sh"; ! hp_config ); result "廃止した HP_MAX_PCT は中止" $? ""
( export MEM_RESERVE_MB=2048; . "$DIR/hugepages.sh"; ! hp_config ); result "廃止した MEM_RESERVE_MB は中止" $? ""

# --- 3) 一時確保と復元（偽の /proc/meminfo と nr_hugepages）---
# $1=MemTotal MiB $2=MemAvailable MiB $3=nr $4=free $5=書いた後に得られる free（空なら書かれた nr と同じ）
fake() {
    rm -rf "$TMP/hp"; mkdir -p "$TMP/hp"
    printf 'MemTotal: %d kB\nMemAvailable: %d kB\n' $(($1*M)) $(($2*M)) >"$TMP/hp/meminfo"
    echo "$3" >"$TMP/hp/nr_hugepages"; echo "$4" >"$TMP/hp/free_hugepages"
    . "$DIR/hugepages.sh"
    HP_DIR="$TMP/hp"; HP_NR="$HP_DIR/nr_hugepages"; HP_MEMINFO="$HP_DIR/meminfo"; GOT="${5:-}"
    hp_free_pages() { if [ "$HP_CHANGED" -eq 1 ]; then echo "${GOT:-$(cat "$HP_NR")}"; else cat "$HP_DIR/free_hugepages"; fi; }
}
( fake 31700 30000 0 0; hp_reserve "$TMP/orig" >"$TMP/log" && [ "$(cat "$HP_NR")" = 1024 ] && [ "$(cat "$TMP/orig")" = 0 ] &&
  hp_restore >>"$TMP/log" && [ "$(cat "$HP_NR")" = 0 ] )
result "合格なら 1024 ページを確保し、終了時に 0 へ戻す" $? "$(cat "$TMP/log")"
rm -f "$TMP/orig"
( fake 7422 6500 0 0; ! hp_reserve "$TMP/orig" >"$TMP/log" && [ "$HP_CHANGED" = 0 ] && [ "$(cat "$HP_NR")" = 0 ] && [ ! -e "$TMP/orig" ] )
result "不合格なら nr_hugepages もファイルも変更しない" $? "$(cat "$TMP/log")"
grep -q '中止: .*2048 MiB.*7422 MiB.*20%' "$TMP/log"; result "不合格の理由に実測値が出る" $? "$(cat "$TMP/log")"
( fake 31700 30000 10 0 700; ! hp_reserve "$TMP/orig" >"$TMP/log" && hp_restore >>"$TMP/log" && [ "$(cat "$HP_NR")" = 10 ] )
result "一部しか確保できなければ中止し、元の 10 に戻す" $? "$(cat "$TMP/log")"
( fake 31700 30000 1024 1024; hp_reserve "$TMP/orig2" >"$TMP/log" && [ "$HP_CHANGED" = 0 ] && [ ! -e "$TMP/orig2" ] )
result "空きが足りていれば変更しない" $? "$(cat "$TMP/log")"

echo "-----"
echo "$(( N - NG ))/${N} PASS"
[ "$NG" -eq 0 ]
