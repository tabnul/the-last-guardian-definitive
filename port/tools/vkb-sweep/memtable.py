#!/usr/bin/env python3
"""Total memory table (issue 45, Steam Deck check). No game run, no game data. Usage:
  python3 -I memtable.py ROOT [--answer-key DIR]
ROOT holds scenes.txt (lines "STAGE SCENE") and arm folders (normal, before, after, normal-after; missing ones are left
out), each with STAGE__SCENE/mem-vkbV.txt (memsample.sh) and the shot.py take vkbV_take1.log/.png/.stats.json (V is 0 for
the normal renderer (the Classic Engine, only builds up to v0.99.3), 1 for the new engine). Total = the highest one-second sum of GTT + VRAM + RAM behind the game's
memory file + anonymous RAM over the take (GiB); a scene is judged only when both takes gave a picture without a fault. Prints a markdown table per scene: total per arm, the gap (new engine after minus normal
renderer), and with --answer-key the picture share >16 against the answer key and its own take-to-take share; also
counters and FPS. Writes ROOT/table.json."""
import json, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = sys.argv[1]
AK = sys.argv[sys.argv.index("--answer-key") + 1] if "--answer-key" in sys.argv else None
CMP = os.path.join(HERE, "compare.py")
ARMS = [("normal", 0), ("before", 1), ("after", 1), ("normal-after", 0)]
STATS = re.compile(r"Frame stats: ([\d.]+) FPS, worst frame ([\d.]+) ms")
logonly = set()
for l in open(os.path.join(HERE, "log-only.txt")):
    w = l.split()
    if len(w) >= 3 and w[0] == "confirmed":
        logonly.add(f"{w[1]}__{w[2]}")
noise = {}
for l in (open(os.path.join(AK, "noise.tsv")) if AK and os.path.exists(os.path.join(AK, "noise.tsv")) else []):
    w = l.rstrip("\n").split("\t")
    if len(w) > 8 and w[0] != "n":
        noise[f"{w[1]}__{w[2]}"] = w[8]


def mem(path):
    peak = {"gtt": 0, "vram": 0, "memfd": 0, "anon": 0}
    best = 0  # the highest total of one sample (not the sum of the parts' separate peaks)
    n = 0
    try:
        for l in open(path):
            w = l.split()
            if not w or not w[0].isdigit() or len(w) < 8:
                continue
            n += 1
            peak["anon"] = max(peak["anon"], int(w[3]))
            peak["gtt"] = max(peak["gtt"], int(w[5]))
            peak["vram"] = max(peak["vram"], int(w[6]))
            peak["memfd"] = max(peak["memfd"], int(w[7]))
            best = max(best, int(w[3]) + int(w[5]) + int(w[6]) + int(w[7]))
    except OSError:
        return None
    if n < 10:
        return None
    peak = {k: v / 1024 for k, v in peak.items()}
    peak["total"] = best / 1024
    peak["samples"] = n
    return peak


def gt16(ref, pic):
    if not (ref and os.path.exists(ref) and os.path.exists(pic)):
        return None
    out = subprocess.run([sys.executable, CMP, ref, pic], capture_output=True, text=True,
                         env=dict(os.environ, COMPARE_LOG_ONLY="0")).stdout
    m = re.search(r">16 ([\d.]+)%", out)
    return float(m[1]) if m else None


def counters(path):
    try:
        d = json.load(open(path))
    except (OSError, ValueError):
        return None
    o = d.get("vkb_objects", {})
    g = o.get("gpu_pool") or {}
    sk = lambda t: sum(v for v in t.values() if isinstance(v, (int, float)) and not isinstance(v, bool)) if isinstance(t, dict) else 0
    return {"pool_mb": g.get("mb"), "refused": g.get("gpu_access_refused"), "outside": g.get("lookups_outside_the_parts"),
            "skipped": sk(d.get("vkb", {}).get("graphics", {}).get("skipped", {})) + sk(d.get("vkb", {}).get("compute", {}).get("skipped", {})),
            "image_mb": o.get("image_mb_live")}


def fps(path):
    last = None
    try:
        for l in open(path, errors="replace"):
            m = STATS.search(l)
            if m:
                last = (float(m[1]), float(m[2]))
    except OSError:
        pass
    return last


rows = []
for line in open(os.path.join(ROOT, "scenes.txt")):
    if not line.split():
        continue
    st, sc = line.split()[:2]
    key = f"{st}__{sc}"
    row = {"scene": sc, "key": key, "log_only": key in logonly, "noise_gt16": noise.get(key)}
    for arm, v in ARMS:
        d = os.path.join(ROOT, arm, key)
        if not os.path.isdir(d):
            continue
        r = {"mem": mem(os.path.join(d, f"mem-vkb{v}.txt")), "fps": fps(os.path.join(d, f"vkb{v}_take1.log"))}
        pic = os.path.join(d, f"vkb{v}_take1.png")
        r["picture"] = os.path.exists(pic)
        r["gt16"] = gt16(os.path.join(AK, key, "vkb0_take1.png") if AK else None, pic)
        if v == 1:
            r["counters"] = counters(os.path.join(d, f"vkb{v}_take1.stats.json"))
        try:
            r["errors"] = sum(1 for l in open(os.path.join(d, f"vkb{v}_take1.log"), errors="replace") if "<Error>" in l or "STOP:" in l)
            r["faults"] = sum(1 for l in open(os.path.join(d, f"vkb{v}_take1.log"), errors="replace") if "Fault: exception" in l)
        except OSError:
            r["errors"] = r["faults"] = None
        row[arm] = r
    rows.append(row)
json.dump(rows, open(os.path.join(ROOT, "table.json"), "w"), indent=1)

f = lambda x: "-" if x is None else f"{x:.2f}"
print("| Scene | normal total | new before | new after | gap after (new - normal) | fits | >16 after (before) | normal take-to-take >16 | FPS before / after | errors before / after |")
print("|---|---|---|---|---|---|---|---|---|---|")
fit = missing = 0
for r in rows:
    tot = {a: (r.get(a) or {}).get("mem") for a, _ in ARMS}
    t = {a: (m or {}).get("total") for a, m in tot.items()}
    gap = None if t["after"] is None or t["normal"] is None else t["after"] - t["normal"]
    # a take without a picture or with a fault is not judged: a game that ended early can look small
    took = all((r.get(a) or {}).get("picture") and not (r.get(a) or {}).get("faults") for a in ("normal", "after"))
    if not took:
        gap = None
    ok = gap is not None and gap <= 0
    fit += ok
    missing += gap is None
    pb, pa = (r.get("before") or {}).get("gt16"), (r.get("after") or {}).get("gt16")
    fb, fa = (r.get("before") or {}).get("fps"), (r.get("after") or {}).get("fps")
    eb, ea = (r.get("before") or {}).get("errors"), (r.get("after") or {}).get("errors")
    name = r["scene"] + (" (log only)" if r["log_only"] else "")
    print(f"| {name} | {f(t['normal'])} | {f(t['before'])} | {f(t['after'])} | {'-' if gap is None else f'{gap:+.2f}'} | {'missing' if gap is None else 'yes' if ok else 'no'} | "
          f"{f(pa)}% ({f(pb)}%) | {r['noise_gt16'] or '-'}% | {f(fb[0]) if fb else '-'} / {f(fa[0]) if fa else '-'} | {eb} / {ea} |")
print(f"\nfits: {fit} of {len(rows)}" + (f" ({missing} without a measurement or a good take on one side: not judged)" if missing else ""))
