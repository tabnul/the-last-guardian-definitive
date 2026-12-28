#!/usr/bin/env python
"""Where the GPU waits: idle gaps between the new engine's GPU submissions in a frame timeline capture, and why (issue 371).

    python timeline_gpu_gaps.py <path of timeline_<tag> (without .bin/.json)> [--frame N]

Needs a capture of the new engine (TLG_VKB=1; /timeline_capture?seconds=10&tag=name or F9) made by a build that records the frame stream's
submissions (stages 11-13 of native_timeline.h) and GPU work on the CPU clock (GpuPass kind 0x30, lean stamps; Linux too since issue 371).
Prints:
  - GPU busy share and idle ms per game frame (from the submissions' GPU begin/end; staging copies count as busy);
  - each idle gap (>= 0.05 ms) by what closed the submission the GPU started next (a game graphics submit, a game compute submit, or an engine
    split) and whether that submission was already at the driver when the GPU ran dry, with the median times between those points;
  - the present calls made under the shared queue lock (stage 15) and the frame stream's waits for that lock (stage 14);
  - with --frame N: every submission of game frames N and N+1 (closed, at the driver, GPU start and end, idle before it), times in ms from the flip.
"""
import argparse
import collections
import json
import sys

import numpy as np

DT = np.dtype([('ns', '<u8'), ('arg', '<u8'), ('arg2', '<u8'), ('type', '<u4'), ('thread', '<u4')])
T_SUBMIT_FLIP, T_ASC_KICK, T_STAGE, T_GPU_PASS = 3, 29, 20, 22
KIND_SUBMISSION, KIND_STAGING = 0x30, 0x31
S_CLOSED, S_CLOSED_BY_GAME, S_QUEUE_SUBMIT, S_LOCK_WAIT, S_PRESENT = 11, 12, 13, 14, 15
SOURCE = {1: 'game graphics submit', 2: 'game compute submit'}
LOW56 = (1 << 56) - 1


def load(base):
    raw = open(base + '.bin', 'rb').read()
    if raw[:8] != b'TLTL0001':
        sys.exit('not a timeline capture')
    count = int(np.frombuffer(raw, '<u8', 1, 8)[0])
    return np.frombuffer(raw, DT, count, 32)


def median(values):
    return f'{np.median(values):.2f}' if values else '-'


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('base')
    ap.add_argument('--frame', type=int, default=None)
    args = ap.parse_args()
    ev = load(args.base)
    meta = json.load(open(args.base + '.json'))
    gpu = ev[ev['type'] == T_GPU_PASS]
    kind = (gpu['arg'] >> 56).astype(int)
    if not np.any(kind == KIND_SUBMISSION):
        sys.exit('no GPU submissions in the capture (old build without GPU clock calibration on this system, or not the new engine)')
    length = (gpu['arg'] & LOW56).astype(np.int64)
    end_all = gpu['ns'].astype(np.int64)
    # lean stamps: whole submissions and their staging copies (with TLG_VKB_STAMPS=1 the per pass kinds would count twice)
    busy = sorted((s, e, k, v) for s, e, k, v in zip(end_all - length, end_all, kind, gpu['arg2'].astype(np.int64)) if k in (KIND_SUBMISSION, KIND_STAGING))
    sub = [(s, e, int(v)) for s, e, k, v in busy if k == KIND_SUBMISSION]
    stage_ev = ev[ev['type'] == T_STAGE]
    stage = (stage_ev['arg'] >> 56).astype(int)
    closed = {int(v): int(t) for v, t, s in zip(stage_ev['arg2'], stage_ev['ns'], stage) if s == S_CLOSED}
    by_game = {int(v): int(a & 0xff) for v, a, s in zip(stage_ev['arg2'], stage_ev['arg'], stage) if s == S_CLOSED_BY_GAME}
    driver = {int(v): int(t) for v, t, s in zip(stage_ev['arg2'], stage_ev['ns'], stage) if s == S_QUEUE_SUBMIT}
    flips = np.sort(ev[ev['type'] == T_SUBMIT_FLIP]['ns'].astype(np.int64))
    lo, hi = busy[0][0], max(e for _, e, _, _ in busy)
    frames = int(np.sum((flips >= lo) & (flips <= hi)))
    if frames == 0:
        print('warning: no game flip inside the GPU window; "a frame" below means the whole window')
        frames = 1

    # idle gaps: time no submission or staging copy ran, each charged to the submission the GPU started next
    gaps, reach = [], busy[0][1]
    for s, e, k, v in busy[1:]:
        if s > reach:
            gaps.append((reach, s, int(v) if k == KIND_SUBMISSION else None))
        reach = max(reach, e)
    idle = sum(e - s for s, e, _ in gaps)
    print(f"capture {meta.get('end_ns', hi) / 1e9 - meta.get('start_ns', lo) / 1e9:.1f} s; GPU window {(hi - lo) / 1e6:.0f} ms, {frames} game frames, "
          f"{len(sub)} submissions ({len(sub) / frames:.1f} a frame)")
    print(f"GPU idle {100 * idle / (hi - lo):.1f}% = {idle / frames / 1e6:.2f} ms a frame")
    if not closed:
        print('(no submission marks: a build before issue 371; the gaps below are not split by cause)')
    classes = collections.defaultdict(lambda: {'n': 0, 'ms': 0.0, 'gpu_after_driver': [], 'driver_after_close': [], 'close_after_idle': []})
    for s, e, v in gaps:
        length_ms = (e - s) / 1e6
        if length_ms < 0.05:
            key = 'short gaps (< 0.05 ms)'
        elif v is None:
            key = 'before a staging copy'
        else:
            who = SOURCE.get(by_game.get(v), 'engine split')
            d, c = driver.get(v), closed.get(v)
            where = 'no driver mark' if d is None else 'reached the driver after the GPU ran dry' if d > s else 'was at the driver already'
            key = f'next submission closed by a {who}, {where}'
            cl = classes[key]
            if d is not None:
                cl['gpu_after_driver'].append((e - d) / 1e6)
            if d is not None and c is not None:
                cl['driver_after_close'].append((d - c) / 1e6)
            if c is not None:
                cl['close_after_idle'].append((c - s) / 1e6)
        classes[key]['n'] += 1
        classes[key]['ms'] += length_ms
    for key, cl in sorted(classes.items(), key=lambda item: -item[1]['ms']):
        print(f"  {cl['ms'] / frames:5.2f} ms a frame, {cl['n'] / frames:4.1f} gaps a frame: {key}")
        if cl['driver_after_close'] or cl['close_after_idle']:
            print(f"        medians: closed {median(cl['close_after_idle'])} ms after the GPU ran dry, at the driver {median(cl['driver_after_close'])} ms "
                  f"after it was closed, GPU start {median(cl['gpu_after_driver'])} ms after the driver got it")
    length_stage = (stage_ev['arg'] & LOW56).astype(np.int64) / 1e6
    for code, name in ((S_PRESENT, 'present calls under the queue lock'), (S_LOCK_WAIT, 'frame stream waits for the queue lock')):
        x = length_stage[stage == code]
        if len(x):
            print(f"{name}: {len(x) / frames:.1f} a frame, {x.sum() / frames:.2f} ms a frame, median {np.median(x):.3f} ms, longest {x.max():.1f} ms")

    if args.frame is not None and args.frame + 2 < len(flips):
        a, b = flips[args.frame], flips[args.frame + 2]
        kicks = ev[ev['type'] == T_ASC_KICK]['ns'].astype(np.int64)
        print(f"\nframes {args.frame}, {args.frame + 1}: flips at 0, {(flips[args.frame + 1] - a) / 1e6:.2f} ms; compute kicks at "
              + ', '.join(f'{(k - a) / 1e6:.1f}' for k in np.sort(kicks) if a <= k < b))
        print('  value  closed by   closed  at driver  GPU start  GPU end  idle before')
        on_gpu = {v: (s, e) for s, e, v in sub}
        prev_end = None
        for v in sorted(v for v, t in closed.items() if a <= t < b):
            s, e = on_gpu.get(v, (None, None))
            gap = (s - prev_end) / 1e6 if s is not None and prev_end is not None and s > prev_end else 0.0
            fmt = lambda t: f'{(t - a) / 1e6:9.2f}' if t is not None else '        -'
            print(f"  {v:6d}  {('graphics' if by_game.get(v) == 1 else 'compute' if by_game.get(v) == 2 else 'split'):9s} {fmt(closed[v])} {fmt(driver.get(v))}"
                  f"  {fmt(s)} {fmt(e)}  {gap:7.2f}")
            if e is not None:
                prev_end = e if prev_end is None else max(prev_end, e)


if __name__ == '__main__':
    main()
