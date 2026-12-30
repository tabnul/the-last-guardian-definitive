#!/usr/bin/env python3
"""Threading self-check of the new engine (issue 327). No AI inside, no second renderer needed.

Photographs each scene with the new engine twice over: once with all its threads on (the defaults, set "T") and once
serial (set "S": the existing off-switches below), with the shot recipe (shot.py: same camera, game paused) and
a burst of pictures per take (SHOT_BURST). A mistake in the order of work between threads shows as a picture that the
serial run never makes: an object, floor or light that is missing, darker, or comes and goes between the pictures of one
burst. The serial run is the reference; its own take-to-take and burst changes are the scene's noise.

Sets (each one take after the other, T and S alternating, so a slow drift hits both):
  T   defaults: pass workers, G-buffer split, two recorders with run-ahead runners, overlap
  S   serial:   TLG_VKB_PAR_ZPASS=0 TLG_VKB_PAR_GBUFFER=0 TLG_VKB_PAR_GSPLIT=0 TLG_VKB_RECORDERS=1 TLG_VKB_SPLICE_AHEAD=0
                (overlap stays on: the GPU still answers the game's visibility questions, as in T)
  S0  deeper (--sets T,S,S0): S plus TLG_VKB_OVERLAP=0 (every submit waits for its work, recording on the engine's own
      thread). With overlap off the engine has no measured answer to visibility questions (log "open_item_D4-09"), so
      things faded by such a question (glare, flares) may differ from T without any thread fault: S0 only tells
      "worker threads" from "overlap" when S is not enough.
Each take keeps the game's counters at the photo (TLG_DEBUG_SERVER_PORT, TAG.stats.json); the report proves from them
that every switch of the set took effect (worker draws 0, split passes 0, 1 recorder, run-ahead off, overlap off for S0).
A serial set whose counters do not prove all its switches gives "SERIAL NOT PROVEN"; a T whose counters do not show
worker passes, two recorders, run-ahead and overlap gives "THREADED NOT PROVEN" (equal pictures would prove nothing).
The pass-worker block is missing from the counters when no pass was ever offered to a worker; it counts as 0 only in a
set that has both TLG_VKB_PAR_ZPASS=0 and TLG_VKB_PAR_GBUFFER=0 and only when the engine's other counters are there.
Also refused or named: fewer than 2 takes or 2 pictures per burst (NO DATA), an OUT that already has takes (mixing runs),
pictures of different sizes; a take whose burst was cut short is left out and listed; the run stops when the GPU
memory guard fired.

Score, per scene: the picture is cut into GRID tiles (default 16x9). For a pair of pictures, a tile's value is the share
of its pixels whose largest colour difference is above 16. Two checks, each per tile:
  flicker      the game stands still during a burst, so its pictures should be equal: FLAGGED when T changes
               within its bursts by more than S does + MARGIN points (default 5) and by more than twice that.
  wrong state  every T picture against the closest S picture; noise = the change between the first pictures of
               different takes (of S and of T: the game moment differs a little per take, so the boy, grass or a
               swinging sign move) and within S's bursts. FLAGGED when above noise + MARGIN and above twice noise.
Extra serial takes (--retakes, default 4): when a scene is FLAGGED by the wrong-state check alone, the reference set
gets one more take at a time (re-scored after each, up to N) before the verdict. Some game states change per take by the
game's own timing, not by threads (issue 327: in AL_a01_SkyAthletics_01 a subtitle was on screen in 5 of 14 takes, in
the threaded and the serial set alike), and two takes per set can, by chance, give T one state and S the other. The
extra takes only add serial pictures a threaded picture may match; the noise still comes from as many takes of each set
as T has, so it does not grow with them. A fault that shows in every T take and in no serial take stays FLAGGED. Limit:
a fault that looks like a state the game itself shows in some serial take (for example a subtitle missing in T while
the game also leaves it out in some takes) can be cleared by the extra takes; so can a fault in a tile whose serial
pictures happen to match the threaded one there. Flicker flags get no extra takes (a burst is compared with itself).
The report says per scene what the first takes gave (verdict, worst tile) and how many extra takes were made
(OUT/retakes.tsv). --analyze scores every take that is in OUT, the extra ones included; it takes nothing.
A scene is FLAGGED when either check is, else CLEAN. The report names the worst tile of each check and writes sheets
(T | S | difference 4x; for a flicker the two T pictures of one burst) for each flagged scene. Known limit: a fault
that is wrong in some takes only and steady within each burst raises the T take-to-take noise and can hide; more takes
make that less likely.
Also per set: log lines at Warning or above, and the kinds of such lines that only one set has.

Usage:
  threadcheck.py OUT [--scenes FILE|STAGE__SCENE,...] [--build DIR] [--sets T,S] [--takes 2] [--burst 5]
                 [--env NAME=VALUE ...] [--margin 5] [--grid 16x9] [--retakes 4] [--analyze]
  OUT       run folder (outside the repo): OUT/<set>/STAGE__SCENE/vkb1_takeN[_bNN].png + .log + .stats.json,
            OUT/report.md, OUT/report.tsv, OUT/sheets/
  --scenes  default threadcheck-scenes.txt next to this script (the 5-scene set)
  --build   the build to run: a worktree or its port folder (default: the port folder this script is in)
  --env     added to every set (for example a switch of the change under test); repeat for more
  --retakes most extra takes of the reference set for a scene FLAGGED by the wrong-state check alone (0 = none)
  --analyze score an OUT that already has its pictures, take nothing
Needs: Python with numpy, ImageMagick, and what shot.py needs (on the box: source /home/runner/loop/build-env and run
with /home/runner/diag/venv/bin/python). Every game start goes through shot.py and its GPU memory guard.
The check sees only the moment of the photo of each scene (the game paused) and only this machine."""
import glob, json, os, re, subprocess, sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import compare  # noqa: E402  (ImageMagick picture bytes)

ANSWER_KEY = os.environ.get("THREADCHECK_ANSWER_KEY", "/home/runner/sweep/answer-key")  # camera.txt per scene
SERIAL = ["TLG_VKB_PAR_ZPASS=0", "TLG_VKB_PAR_GBUFFER=0", "TLG_VKB_PAR_GSPLIT=0", "TLG_VKB_RECORDERS=1", "TLG_VKB_SPLICE_AHEAD=0"]
SETS = {"T": [], "S": SERIAL, "S0": SERIAL + ["TLG_VKB_OVERLAP=0"]}
PORT = "8790"  # debug server port for the counters (TAG.stats.json)


def get(d, *path):
    for k in path:
        if not isinstance(d, dict) or k not in d:
            return None
        d = d[k]
    return d


def proof(stats, switches=()):
    """What the take's counters say about each threading switch: name -> (value, on?). None: not in the counters."""
    rec = get(stats, "vkb", "compute", "stream", "recorder") or {}
    if rec and "par_zpass" not in stats and {"TLG_VKB_PAR_ZPASS=0", "TLG_VKB_PAR_GBUFFER=0"} <= set(switches):
        # the engine publishes its pass-worker counters only from the hand-over to a worker (ParPublish, called from
        # ParKick / ParKickG); both switches keep every pass from being offered, so with the engine's own counters
        # present the missing block means: no pass went to a worker. Without both switches a missing block stays unproven.
        stats = dict(stats, par_zpass={"draw": {"worker_draws": 0}, "gbuffer_split_passes": 0, "worker_tasks_us_by_pass": [[0, 0]]})
    r4a = rec.get("r4a_recorders_submissions_jobs_transition_jobs_worker_waits_batches")
    tasks = get(stats, "par_zpass", "worker_tasks_us_by_pass")  # per view: [tasks run on a worker, their microseconds]
    worker_tasks = sum(t[0] for t in tasks if isinstance(t, list) and t) if isinstance(tasks, list) else None
    out = {
        "pass workers (worker draws)": (get(stats, "par_zpass", "draw", "worker_draws"), None),
        "pass workers (worker tasks)": (worker_tasks, None),
        "G-buffer split (split passes)": (get(stats, "par_zpass", "gbuffer_split_passes"), None),
        "recorders": (r4a[0] if isinstance(r4a, list) and r4a else None, None),
        "recorder thread": (rec.get("on"), None),
        "run-ahead (on)": (get(rec, "ahead", "on"), None),
        "run-ahead (runner splices)": (get(rec, "ahead", "splices"), None),
        "overlap": (get(stats, "vkb_sync", "overlap", "on"), None),
    }
    on = {"pass workers (worker draws)": lambda v: v > 0, "pass workers (worker tasks)": lambda v: v > 0,
          "G-buffer split (split passes)": lambda v: v > 0, "recorders": lambda v: v > 1, "recorder thread": bool,
          "run-ahead (on)": bool, "run-ahead (runner splices)": lambda v: v > 0, "overlap": bool}
    return {k: (v, None if v is None else bool(on[k](v))) for k, (v, _) in out.items()}


# per set, the switches that must be off for the set to count (None: not checked)
MUST_BE_OFF = {"S": ["pass workers (worker draws)", "pass workers (worker tasks)", "G-buffer split (split passes)",
                     "recorders", "run-ahead (on)", "run-ahead (runner splices)"]}
MUST_BE_OFF["S0"] = MUST_BE_OFF["S"] + ["overlap", "recorder thread"]
MUST_BE_ON = {"T": ["pass workers (worker draws)", "pass workers (worker tasks)", "recorders", "run-ahead (on)", "overlap"]}  # T really threaded


def read_scenes(arg):
    if arg is None:
        arg = os.path.join(HERE, "threadcheck-scenes.txt")
    if os.path.isfile(arg):
        with open(arg) as f:
            names = [l.split("#", 1)[0].strip() for l in f]
    else:
        names = arg.split(",")
    names = [n for n in names if n]
    for n in names:
        if "__" not in n:
            sys.exit(f"scene {n!r}: write STAGE__SCENE")
    return names


def take(out, sets, scene, build, extra, burst, n):
    """Runs take n of every set (shot.py, one take each). Returns per set whether the take gave its pictures."""
    stage, name = scene.split("__", 1)
    oks = []
    for s in sets:
        folder = os.path.join(out, s, scene)
        os.makedirs(folder, exist_ok=True)
        cam = os.path.join(folder, "camera.txt")
        if not os.path.exists(cam):  # one camera for all sets: the answer key's, else the first set's first take
            for src in (os.path.join(ANSWER_KEY, scene, "camera.txt"), os.path.join(out, sets[0], scene, "camera.txt")):
                if os.path.exists(src):
                    with open(src) as a, open(cam, "w") as b:
                        b.write(a.read())
                    break
        env = dict(os.environ, SHOT_BURST=str(burst))
        if build:
            env["SHOT_PORT"] = build
        cmd = [sys.executable, os.path.join(HERE, "shot.py"), os.path.join(out, s), stage, name, "1", "1",
               f"TLG_DEBUG_SERVER_PORT={PORT}"] + extra + SETS[s]
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        status = [l for l in r.stdout.splitlines() if re.match(r"vkb1_take\d+:", l)]
        oks.append(bool(status) and ": ok " in status[-1])
        print(f"{scene} {s} take {n}: {status[-1] if status else 'no status (' + r.stdout.strip()[-200:] + r.stderr.strip()[-300:] + ')'}",
              flush=True)
        guard = [l for l in r.stdout.splitlines() if "remaining takes not started" in l]  # shot.py's line once the guard fired
        if guard:  # the GPU memory guard stopped the game: no more starts in this run
            sys.exit(f"stopped: the GPU memory guard fired ({guard[-1].strip()})")
    return oks


def load(path):
    w, h, data = compare.rgb(path)
    return np.frombuffer(data, dtype=np.uint8).reshape(h, w, 3).astype(np.int16)


def tiles(a, b, gx, gy):
    """Per tile: % of pixels whose largest channel difference is above 16."""
    off = (np.abs(a - b).max(axis=2) > 16)
    h, w = off.shape
    ys, xs = np.linspace(0, h, gy + 1).astype(int), np.linspace(0, w, gx + 1).astype(int)
    return np.array([[off[ys[j]:ys[j + 1], xs[i]:xs[i + 1]].mean() * 100 for i in range(gx)] for j in range(gy)]), off.mean() * 100


def pictures(out, s, scene):
    """The usable pictures of a set: {take: [paths of its burst]} (a take whose first picture failed is left out)."""
    d = os.path.join(out, s, scene)
    takes = {}
    for p in sorted(glob.glob(os.path.join(d, "vkb1_take*.png"))):
        m = re.match(r"vkb1_take(\d+)(?:_b\d+)?\.png$", os.path.basename(p))
        if m:
            takes.setdefault(int(m[1]), []).append(p)
    takes = {t: sorted(v, key=lambda p: (len(p), p)) for t, v in takes.items() if os.path.exists(os.path.join(d, f"vkb1_take{t}.png"))}
    full = max((len(v) for v in takes.values()), default=0)
    short = sorted(t for t, v in takes.items() if len(v) < full)  # a burst cut short (crash, failed picture): left out
    return {t: v for t, v in takes.items() if t not in short}, short


LEVEL = re.compile(r"<(Warning|Error|Critical)>")


def kind(line):
    """A log line without its numbers: the kind of message."""
    line = line.split("> ", 1)[-1]
    return re.sub(r"0x[0-9a-fA-F]+|\d+(\.\d+)?", "#", line)[:160]


def logs(out, s, scene):
    n, kinds, d409, takes = 0, set(), 0, 0
    for p in glob.glob(os.path.join(out, s, scene, "vkb1_take*.log")):
        takes += 1
        with open(p, errors="replace") as f:
            for line in f:
                if "open_item_D4-09" in line:
                    d409 += 1
                if LEVEL.search(line):
                    n += 1
                    kinds.add(kind(line.strip()))
    return {"takes": takes, "warn_lines": n, "kinds": kinds, "d409": d409}


def sheet(a, b, path):
    """T | S | difference 4x, half size, as JPEG (ImageMagick)."""
    d = np.clip(np.abs(a - b) * 4, 0, 255)
    img = np.concatenate([a, b, d], axis=1).astype(np.uint8)
    h, w, _ = img.shape
    ppm = path + ".ppm"
    with open(ppm, "wb") as f:
        f.write(f"P6 {w} {h} 255\n".encode() + img.tobytes())
    subprocess.run(compare.im(ppm, "-resize", "50%", "-quality", "90", path), check=False)
    os.remove(ppm)


def reference(sets):
    """The set the others are judged against: S, else the last one given."""
    return "S" if "S" in sets else sets[-1]


UNSTABLE_WHOLE = 20.0  # share of pixels off by more than 16 between takes of the serial set


def score(out, scene, sets, gx, gy, margin):
    ref = reference(sets)
    for f in glob.glob(os.path.join(out, "sheets", glob.escape(scene) + "__*.jpg")):  # sheets of an earlier score (before extra takes)
        os.remove(f)
    row = {"scene": scene}
    P, short = {}, {}
    for s in sets:
        P[s], short[s] = pictures(out, s, scene)
    row["short"] = {s: short[s] for s in sets if short[s]}
    row["frames"] = {s: sum(len(v) for v in P[s].values()) for s in sets}
    row["takes"] = {s: sorted(P[s]) for s in sets}
    # switch proof, per set: every take's counters
    proofs = {}
    for s in sets:
        bad, missing = set(), 0
        for t in P[s]:
            f = os.path.join(out, s, scene, f"vkb1_take{t}.stats.json")
            if not os.path.exists(f):
                missing += 1
                continue
            with open(f) as fh:
                pr = proof(json.load(fh), SETS[s])
            for k in MUST_BE_OFF.get(s, []):
                if pr[k][1] is not False:
                    bad.add(f"{k}={pr[k][0]}")
            for k in MUST_BE_ON.get(s, []):
                if pr[k][1] is not True:
                    bad.add(f"{k}={pr[k][0]}")
            proofs.setdefault(s, pr)
        ok = not bad and not missing and bool(P[s])
        proofs[s + "_ok"] = ok
        proofs[s + "_why"] = ", ".join(sorted(bad)) + (f"; {missing} takes without counters" if missing else "")
    row["proof"] = proofs
    row["logs"] = {s: logs(out, s, scene) for s in sets}
    img = {s: {p: load(p) for v in P[s].values() for p in v} for s in sets}
    bursts = [len(v) for x in ("T", ref) for v in P[x].values()]
    if len(P[ref]) < 2 or len(P["T"]) < 2 or min(bursts, default=0) < 2:  # take-to-take noise and the flicker check need both
        row["verdict"] = "NO DATA"
        row["why"] = f"takes T {len(P['T'])}, {ref} {len(P[ref])}; shortest burst {min(bursts, default=0)} (need 2 and 2)"
        return row
    if not proofs[ref + "_ok"]:
        row["verdict"] = "SERIAL NOT PROVEN"
        return row
    if not proofs["T_ok"]:  # T must really have run its threads, else equal pictures prove nothing
        row["verdict"] = "THREADED NOT PROVEN"
        return row
    if len({a.shape for v in img.values() for a in v.values()}) > 1:
        row["verdict"] = "PICTURE SIZES DIFFER"
        return row
    n_noise = len(P["T"])  # the noise comes from as many takes of each set as T has: extra serial takes (--retakes) only add
                           # pictures a threaded picture may match, they never raise the noise

    def change(st, within):
        """Per tile, the largest change between pictures of set st, over its first n_noise takes: within one take's
        burst (neighbours), or between the first pictures of different takes."""
        m, mw = np.zeros((gy, gx)), 0.0
        first = [P[st][t] for t in sorted(P[st])[:n_noise]]
        groups = first if within else [[v[0] for v in first]]
        for g in groups:
            pairs = zip(g, g[1:]) if within else [(g[i], g[j]) for i in range(len(g)) for j in range(i + 1, len(g))]
            for x, y in pairs:
                t, w = tiles(img[st][x], img[st][y], gx, gy)
                m, mw = np.maximum(m, t), max(mw, w)
        return m, mw
    burst_ref, _ = change(ref, True)
    takes_ref, row["noise_whole"] = change(ref, False)
    if row["noise_whole"] > UNSTABLE_WHOLE:  # the serial reference itself differs this much between takes: the scene moves
        row["verdict"] = "NOT JUDGEABLE"      # (a creature walks through), so a threaded-vs-serial difference proves nothing
        row["why"] = f"serial take-to-take change {row['noise_whole']:.1f}% of the picture (limit {UNSTABLE_WHOLE:.0f}%)"
        return row
    for s in [x for x in sets if x != ref]:
        if s != "T" and not proofs[s + "_ok"]:
            row[s] = None
            continue
        # check 1, flicker: the game stands still during a burst, so a tile that changes within the bursts of s
        # more than within those of the reference comes and goes between frames
        burst_s, _ = change(s, True)
        f_ex = burst_s - burst_ref
        f_flag = (f_ex > margin) & (burst_s > 2 * burst_ref)
        fj, fi = np.unravel_index(int(np.argmax(f_ex)), f_ex.shape)
        # check 2, wrong state: every picture of s against the closest reference picture (per tile); the noise is the
        # change between takes (the game moment differs a little per take: the boy, grass, a swinging sign) of the
        # reference and of s itself, and the burst changes of the reference
        takes_s, _ = change(s, False)
        noise = np.maximum(np.maximum(takes_ref, takes_s), burst_ref)
        cross = np.zeros((gy, gx))
        who = np.empty((gy, gx), dtype=object)
        whole = 0.0
        for p, a in img[s].items():
            best, bw, bwho = None, None, None
            for q, b in img[ref].items():
                t, w = tiles(a, b, gx, gy)
                if best is None:
                    best, bw, bwho = t, w, np.full((gy, gx), q, dtype=object)
                else:
                    closer = t < best
                    bwho[closer] = q
                    best, bw = np.minimum(best, t), min(bw, w)
            for j, i in zip(*np.nonzero(best > cross)):
                who[j, i] = (p, bwho[j, i])
            cross, whole = np.maximum(cross, best), max(whole, bw)
        excess = cross - noise
        j, i = np.unravel_index(int(np.argmax(excess)), excess.shape)
        flag = (excess > margin) & (cross > 2 * noise)
        row[s] = {"flag": bool(flag.any() or f_flag.any()), "tiles": int(flag.sum()), "excess": float(excess[j, i]),
                  "cross": float(cross[j, i]), "noise": float(noise[j, i]), "tile": (int(i), int(j)), "whole": whole,
                  "pair": tuple(os.path.relpath(x, out) for x in who[j, i]) if who[j, i] else None,
                  "flicker": bool(f_flag.any()), "f_tiles": int(f_flag.sum()), "f_tile": (int(fi), int(fj)),
                  "f_s": float(burst_s[fj, fi]), "f_ref": float(burst_ref[fj, fi])}
        os.makedirs(os.path.join(out, "sheets"), exist_ok=True)
        if flag.any() and who[j, i]:
            sheet(img[s][who[j, i][0]], img[ref][who[j, i][1]], os.path.join(out, "sheets", f"{scene}__{s}-vs-{ref}.jpg"))
        if f_flag.any():  # the burst pair of s with the largest change in the flicker tile
            best_pair, best_v = None, -1.0
            for g in P[s].values():
                for x, y in zip(g, g[1:]):
                    v = tiles(img[s][x], img[s][y], gx, gy)[0][fj, fi]
                    if v > best_v:
                        best_pair, best_v = (x, y), v
            sheet(img[s][best_pair[0]], img[s][best_pair[1]], os.path.join(out, "sheets", f"{scene}__{s}-flicker.jpg"))
    row["verdict"] = "FLAGGED" if row.get("T") and row["T"]["flag"] else "CLEAN"
    return row


def report(out, rows, sets, gx, gy, margin):
    ref = reference(sets)
    md = [f"# Threading self-check: {out}", "",
          f"Sets: {', '.join(sets)}; reference {ref}. Tiles {gx}x{gy}, values = share of pixels off by more than 16. FLAGGED = a tile where "
          f"(wrong state) T differs from the closest {ref} picture by more than the noise + {margin} points and more than twice the noise "
          f"(noise = change between takes of {ref} and of T, and within {ref}'s bursts), or (flicker) T changes within its bursts by more "
          f"than {ref} does + {margin} points and more than twice that.", "",
          "| scene | verdict | wrong state: worst tile (x,y) | T vs closest " + ref + " % | noise % | tiles over | flicker: worst tile (x,y) "
          "| T burst change % | " + ref + " burst change % | tiles over | whole T vs " + ref + " % | " + ref + " whole take-to-take % | frames "
          + "/".join(sets) + " | warn lines " + "/".join(sets) + " | D4-09 " + "/".join(sets) + " |",
          "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|"]
    tsv = ["scene\tverdict\ttile\tcross\tnoise\texcess\ttiles_over\twhole\tnoise_whole\tpair\tf_tile\tf_T\tf_ref\tf_tiles"]
    for r in rows:
        t = r.get("T")
        fr = "/".join(str(r["frames"][s]) for s in sets)
        wl = "/".join(str(r["logs"][s]["warn_lines"]) for s in sets)
        d4 = "/".join(str(r["logs"][s]["d409"]) for s in sets)
        if t:
            md.append(f"| {r['scene']} | **{r['verdict']}** | {t['tile']} | {t['cross']:.1f} | {t['noise']:.1f} | {t['tiles']} | {t['f_tile']} | "
                      f"{t['f_s']:.1f} | {t['f_ref']:.1f} | {t['f_tiles']} | {t['whole']:.2f} | {r['noise_whole']:.2f} | {fr} | {wl} | {d4} |")
            tsv.append(f"{r['scene']}\t{r['verdict']}\t{t['tile']}\t{t['cross']:.2f}\t{t['noise']:.2f}\t{t['excess']:.2f}\t{t['tiles']}\t"
                       f"{t['whole']:.3f}\t{r['noise_whole']:.3f}\t{t['pair']}\t{t['f_tile']}\t{t['f_s']:.2f}\t{t['f_ref']:.2f}\t{t['f_tiles']}")
        else:
            md.append(f"| {r['scene']} | **{r['verdict']}** {r.get('why', '')} |" + " |" * 11 + f" {fr} | {wl} | {d4} |")
            tsv.append(f"{r['scene']}\t{r['verdict']}")
    md.append("")  # the list below must not join the table
    retakes = {}
    if os.path.exists(os.path.join(out, "retakes.tsv")):
        with open(os.path.join(out, "retakes.tsv")) as f:
            for line in f:
                x = line.rstrip("\n").split("\t")
                retakes[x[0]] = x
    extra_lines = []
    for r in rows:
        n = {s: len(r["takes"][s]) for s in sets} if "takes" in r else {}
        x = retakes.get(r["scene"])
        if x:
            extra_lines.append(f"- {r['scene']}: {x[1]} after the first takes (wrong state, worst tile {x[2]}: {x[3]}% against noise "
                               f"{x[4]}%), then {x[5]} extra {ref} takes ({x[6]} of them failed): **{r['verdict']}** with "
                               f"{n.get('T', 0)} T and {n.get(ref, 0)} {ref} takes (noise from up to {n.get('T', 0)} takes of each set)")
        elif n and n[ref] != n["T"]:
            extra_lines.append(f"- {r['scene']}: {n[ref]} {ref} takes and {n['T']} T takes in OUT (noise from up to "
                               f"{n['T']} takes of each set)")
    md += extra_lines
    for r in rows:
        for s, t in r.get("short", {}).items():
            md.append(f"- {r['scene']} {s}: takes {t} left out (burst cut short)")
    md += ["", "## Switch proof (counters at the photo, first take of each set; every take checked)", "",
           "| scene | set | " + " | ".join(proof({}).keys()) + " | took effect |", "|---|---|" + "---|" * (len(proof({})) + 1)]
    for r in rows:
        for s in sets:
            pr = r["proof"].get(s)
            if not pr:
                md.append(f"| {r['scene']} | {s} | no counters |" + " |" * len(proof({})))
                continue
            ok = "yes" if r["proof"][s + "_ok"] else "NO: " + r["proof"][s + "_why"]
            md.append(f"| {r['scene']} | {s} | " + " | ".join(str(v[0]) for v in pr.values()) + f" | {ok} |")
    md += ["", "## Log kinds (Warning and above) only one set has", ""]
    for r in rows:
        for s in sets:
            others = set().union(*[r["logs"][o]["kinds"] for o in sets if o != s]) if len(sets) > 1 else set()
            only = sorted(r["logs"][s]["kinds"] - others)
            for k in only[:8]:
                md.append(f"- {r['scene']} {s} only: `{k}`")
            if len(only) > 8:
                md.append(f"- {r['scene']} {s} only: {len(only) - 8} more kinds")
    for s in [x for x in sets if x not in ("T", ref)]:
        md += ["", f"## {s} against {ref} (for telling causes apart, not part of the verdict)", ""]
        for r in rows:
            x = r.get(s)
            if x:
                md.append(f"- {r['scene']}: {'over' if x['flag'] else 'within'} {ref} noise; worst tile {x['tile']} {x['cross']:.1f}% "
                          f"(noise {x['noise']:.1f}%), whole {x['whole']:.2f}%")
            else:
                md.append(f"- {r['scene']}: no data or switches not proven ({r['proof'].get(s + '_why', '')})")
    with open(os.path.join(out, "report.md"), "w") as f:
        f.write("\n".join(md) + "\n")
    with open(os.path.join(out, "report.tsv"), "w") as f:
        f.write("\n".join(tsv) + "\n")
    print("\n".join(md[:6 + len(rows)] + extra_lines))
    print(f"\nreport: {os.path.join(out, 'report.md')}")


def main():
    args = sys.argv[1:]
    if not args or args[0].startswith("-"):
        sys.exit(__doc__)
    out = os.path.abspath(args.pop(0))
    opts = {"--scenes": None, "--build": None, "--sets": "T,S", "--takes": "2", "--burst": "5", "--margin": "5", "--grid": "16x9", "--retakes": "4"}
    extra, analyze = [], False
    while args:
        a = args.pop(0)
        if a == "--analyze":
            analyze = True
        elif a == "--env" and args:
            extra.append(args.pop(0))
        elif a in opts and args:
            opts[a] = args.pop(0)
        else:
            sys.exit(f"unknown or incomplete argument {a!r}\n\n{__doc__}")
    sets = opts["--sets"].split(",")
    if "T" not in sets or any(s not in SETS for s in sets) or len(sets) < 2:
        sys.exit(f"--sets: T and at least one of {', '.join(k for k in SETS if k != 'T')}")
    if any("=" not in e for e in extra):
        sys.exit("--env takes NAME=VALUE")
    gx, gy = (int(x) for x in opts["--grid"].split("x"))
    margin = float(opts["--margin"])
    scenes = read_scenes(opts["--scenes"])
    build = opts["--build"]
    if build:
        build = os.path.abspath(build)
        if os.path.isdir(os.path.join(build, "port")):
            build = os.path.join(build, "port")
        if not os.path.isfile(os.path.join(build, "launcher", "tlg_run.py")):
            sys.exit(f"--build {build}: no launcher/tlg_run.py there")
    if not re.fullmatch(r"[0-9]+", opts["--retakes"]):
        sys.exit("--retakes: 0 or more")
    if int(opts["--takes"]) < 2 or int(opts["--burst"]) < 2:
        sys.exit("--takes and --burst: 2 or more (take-to-take noise and the flicker check need them)")
    if not analyze:
        used = [f"{s}/{sc}" for s in sets for sc in scenes if glob.glob(os.path.join(out, s, sc, "vkb1_take*"))]
        if used:
            sys.exit(f"{out} already has takes ({', '.join(used[:3])}...): use a new OUT, or --analyze to score what is there")
    os.makedirs(out, exist_ok=True)
    if not analyze:
        with open(os.path.join(out, "run.txt"), "a") as f:
            f.write(f"build={build or os.path.dirname(os.path.dirname(HERE))} sets={sets} takes={opts['--takes']} burst={opts['--burst']} "
                    f"env={extra} scenes={scenes}\n")
        for scene in scenes:
            for n in range(1, int(opts["--takes"]) + 1):
                take(out, sets, scene, build, extra, int(opts["--burst"]), n)
            # a wrong state alone may be a game state that changes per take: more serial takes until a serial take shows
            # the threaded picture too, or the limit (a fault that shows in no serial take stays FLAGGED)
            ref, first, done, failed = reference(sets), None, 0, 0
            for k in range(int(opts["--retakes"])):
                r = score(out, scene, sets, gx, gy, margin)
                first = first or r
                if r["verdict"] != "FLAGGED" or r["T"]["flicker"]:
                    break
                ok = take(out, [ref], scene, build, extra, int(opts["--burst"]), int(opts["--takes"]) + 1 + k)
                done, failed = done + 1, failed + (not ok[0])
            if done:
                t = first["T"]
                with open(os.path.join(out, "retakes.tsv"), "a") as f:
                    f.write(f"{scene}\t{first['verdict']}\t{t['tile']}\t{t['cross']:.1f}\t{t['noise']:.1f}\t{done}\t{failed}\n")
    rows = [score(out, sc, sets, gx, gy, margin) for sc in scenes]
    report(out, rows, sets, gx, gy, margin)
    sys.exit(1 if any(r["verdict"] != "CLEAN" for r in rows) else 0)


if __name__ == "__main__":
    main()
