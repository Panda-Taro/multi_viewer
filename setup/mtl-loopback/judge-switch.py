#!/usr/bin/env python3
"""run-receiver-1b-loopback.sh の試験 U（1080/59.94p、受信中の切り替え、拒否）の判定。

ログを読むだけで、受信部にも OS にも触れない。標準ライブラリだけを使う。

  judge-switch.py steady DIR CH[,CH…] LINES
      系統が最初から最後まで欠けずに受信を続けたか（受信部の fields.csv）
  judge-switch.py switch DIR CH TAG,TAG,…
      系統 CH の素材が、送信側の系統 TAG の順に切り替わったか（受け側の consumer-fields.csv の
      tag_channel＝送信プログラムが画素に書いた系統番号）と、それぞれの区間で欠けずに受信したか
  judge-switch.py reject DIR STEP…
      拒否した操作の記録と、その後の状態（status-history.jsonl）
      STEP＝秒/系統/種類/操作/拒否した素材/続くはずの状態/続くはずの素材

出力は 1 行に 1 件。行頭が「NG 動作」「NG 欠け」のものが不合格。
終了コード: 0=合格／1=動作の不合格がある／2=欠けの不合格だけがある／3=ログが無い・読めない
"""
import csv
import json
import os
import sys

RTP_PER = 1501.5  # 90kHz ÷ 59.94。1080/59.94i の 1 フィールドと 1080/59.94p の 1 フレームは同じ
EDGE_MS = 500.0   # 送信の始まりと終わりは数えない
bad_op = 0
bad_loss = 0


def ng_op(msg):
    global bad_op
    bad_op += 1
    print("  NG 動作 " + msg)


def ng_loss(msg):
    global bad_loss
    bad_loss += 1
    print("  NG 欠け " + msg)


def finish():
    sys.exit(1 if bad_op else (2 if bad_loss else 0))


def rows(path, ch):
    with open(path, encoding="utf-8", newline="") as f:
        return [r for r in csv.DictReader(f) if r["channel"] == str(ch)]


def losses(rs):
    """(欠けのある枚数, rtp_timestamp が飛んだ枚数)"""
    inc = sum(1 for r in rs if r["complete"] != "1")
    gap = 0
    for a, b in zip(rs, rs[1:]):
        d = (int(b["rtp_timestamp"]) - int(a["rtp_timestamp"])) % (1 << 32)
        gap += abs(round(d / RTP_PER) - 1)
    return inc, gap


def t_of(r):
    return float(r["arrival_ms"])


def steady(d, chs, lines):
    for ch in chs.split(","):
        rs = rows(os.path.join(d, "fields.csv"), ch)
        if len(rs) < 2:
            ng_loss(f"系統{ch}: 受信した記録が無い")
            continue
        t0, t1 = t_of(rs[0]) + EDGE_MS, t_of(rs[-1]) - EDGE_MS
        mid = [r for r in rs if t0 <= t_of(r) <= t1]
        inc, gap = losses(mid)
        ainc, agap = losses(rs)
        got = sorted({r["field_lines"] for r in rs})
        print(f"  系統{ch}: {len(mid)} 枚で、欠け {inc}、抜け {gap}（前後 0.5 秒を含めると {len(rs)} 枚、欠け {ainc}、抜け {agap}）、"
              f"ライン数 {'・'.join(got)}")
        if not mid or inc or gap:
            ng_loss(f"系統{ch}: 欠け {inc}、抜け {gap}（どちらも 0 のはず）")
        if got != [lines]:
            ng_op(f"系統{ch}: 1 枚のライン数が {'・'.join(got)}（期待 {lines}）")


def switch(d, ch, tags):
    want = tags.split(",")
    con = [r for r in rows(os.path.join(d, "consumer-fields.csv"), ch) if r["tag_channel"] != "0"]
    runs = []  # [系統番号, 最初の到着, 最後の到着, 枚数]
    for r in con:
        if runs and runs[-1][0] == r["tag_channel"]:
            runs[-1][2] = t_of(r)
            runs[-1][3] += 1
        else:
            runs.append([r["tag_channel"], t_of(r), t_of(r), 1])
    print(f"  系統{ch} で受け側が見た送信側の系統番号: " + (" → ".join(f"{r[0]}（{r[3]} 枚）" for r in runs) or "なし"))
    if [r[0] for r in runs] != want:
        ng_op(f"系統{ch}: 素材の並びが {'→'.join(want)} のとおりでない")
        return
    rx = rows(os.path.join(d, "fields.csv"), ch)
    for i, (tag, a, b, _) in enumerate(runs):
        # 区間の間（前の素材の最後の 1 枚の後から、新しい素材の最初の 1 枚まで）は切り替え中として数えない
        seg = [r for r in rx if a <= t_of(r) <= b]
        while seg and seg[0]["complete"] != "1":
            seg.pop(0)  # 途中から受け始めた最初の 1 枚
        if i == 0:
            seg = [r for r in seg if t_of(r) >= a + EDGE_MS]
        if i == len(runs) - 1:
            seg = [r for r in seg if t_of(r) <= b - EDGE_MS]
        inc, gap = losses(seg)
        span = t_of(seg[-1]) - t_of(seg[0]) if len(seg) > 1 else 0.0
        rate = (len(seg) - 1) / span * 1000 if span else 0.0
        off = f"、前の素材の最後の 1 枚から {a - runs[i - 1][2]:.1f} ms" if i else ""
        print(f"    区間{i + 1}（送信側の系統{tag}）: {len(seg)} 枚、{rate:.3f}/s、欠け {inc}、抜け {gap}{off}")
        if inc or gap:
            ng_loss(f"系統{ch} 区間{i + 1}: 欠け {inc}、抜け {gap}（どちらも 0 のはず）")
        if not 59.94 * 0.98 <= rate <= 59.94 * 1.02:
            ng_loss(f"系統{ch} 区間{i + 1}: {rate:.3f}/s（期待 59.94 ±2%）")


def snapshots(path):
    with open(path, encoding="utf-8") as f:
        text = f.read()
    dec, pos, out = json.JSONDecoder(), 0, []
    while True:
        while pos < len(text) and text[pos].isspace():
            pos += 1
        if pos >= len(text):
            return out
        obj, pos = dec.raw_decode(text, pos)
        out.append(obj)


REASON_HAS = {"duplicate": "で選択中のSenderです", "limit_1080p5994": "2系統までです", "sdp": "対応範囲外"}


def reject(d, steps):
    snaps = snapshots(os.path.join(d, "status-history.jsonl"))
    count = {}
    for step in steps:
        at, ch, kind, op, fname, state, keep = step.split("/")
        n = count[ch] = count.get(ch, 0) + 1
        name = f"{at} 秒 系統{ch} {'有効化' if op == 'enable' else '素材の設定'}（{fname}）"
        vs = [s["video"][int(ch) - 1] for s in snaps]
        vs = [v for v in vs if (v.get("last_rejection") or {}).get("count") == n]
        if not vs:
            ng_op(f"{name}: {n} 回目の拒否の記録が、状態 JSON に無い")
            continue
        errs = set()
        for v in vs:
            r = v["last_rejection"]
            for what, got, exp in (
                    ("種類", r.get("kind"), kind), ("操作", r.get("operation"), op),
                    ("拒否した素材", os.path.basename(r.get("sdp_file") or ""), fname),
                    ("config_state", v.get("config_state"), state),
                    ("enabled", v.get("enabled"), state != "disabled"),
                    ("state", v.get("state"), "receiving" if state == "active" else state),
                    ("今の素材", os.path.basename((v.get("sdp") or {}).get("file") or ""), keep)):
                if got != exp:
                    errs.add(f"{what} {got}（期待 {exp}）")
            if REASON_HAS[kind] not in (r.get("reason") or ""):
                errs.add(f"理由が {r.get('reason')}")
            if not r.get("at"):
                errs.add("時刻 at が無い")
            if abs(float(r.get("t", -99)) - float(at)) > 1.0:
                errs.add(f"時刻 t={r.get('t')}（期待 {at} 秒ごろ）")
        r, v = vs[-1]["last_rejection"], vs[-1]
        print(f"  {name} → {r.get('kind')}「{r.get('reason')}」{r.get('at')}。"
              f"その後も {v.get('config_state')}、素材 {os.path.basename((v.get('sdp') or {}).get('file') or '')}（{len(vs)} 回の記録）")
        for e in sorted(errs):
            ng_op(f"{name}: {e}")


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    a = sys.argv[1:]
    try:
        if len(a) == 4 and a[0] == "steady":
            steady(a[1], a[2], a[3])
        elif len(a) == 4 and a[0] == "switch":
            switch(a[1], a[2], a[3])
        elif len(a) >= 3 and a[0] == "reject":
            reject(a[1], a[2:])
        else:
            print(__doc__)
            sys.exit(3)
    except (OSError, ValueError, KeyError, IndexError, TypeError) as e:
        print(f"  NG ログを読めない: {type(e).__name__}: {e}")
        sys.exit(3)
    finish()


if __name__ == "__main__":
    main()
