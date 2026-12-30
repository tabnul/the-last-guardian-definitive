"""The physics step's critical path, from /new_engine?havok=1 of the running game (part 262144 on) or from a saved copy of it.
havok_show.py URL-or-file [save.json]      URL: http://127.0.0.1:7777/new_engine?havok=1
A graph: tasks that overlap in time or wait for one another. Its critical path: the longest chain of (task, a task that waited for it).
"at best": every graph as short as max(critical path, task time / threads), the time outside the graphs as it is (no scheduler changes that)."""
import collections, json, os, sqlite3, sys, urllib.request

src = sys.argv[1]
j = json.loads(urllib.request.urlopen(src, timeout=60).read() if src.startswith('http') else open(src, 'rb').read())
if len(sys.argv) > 2:
    json.dump(j, open(sys.argv[2], 'w'))
names, kb = {}, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../../../kb/engine.db')
if os.path.exists(kb):
    for a, n in sqlite3.connect('file:' + kb.replace('\\', '/') + '?mode=ro', uri=True).execute('select address, name from functions'):
        if a and len(a) == 8:
            try: names[int(a, 16)] = n
            except ValueError: pass
us = lambda t: t / j['tsc_per_us']
rows = sorted((r for r in j['rows']), key=lambda r: r[1])
mean = lambda v: sum(v) / len(v) if v else 0.0
S = collections.defaultdict(list)
total, critical, counts = collections.Counter(), collections.Counter(), collections.Counter()
steps = [s for s in j['steps'] if any(s[1] <= r[1] < s[2] for r in rows)]
for _, a, b in steps:
    T = [r for r in rows if a <= r[1] < b]
    by_record = collections.defaultdict(list)
    for i, r in enumerate(T): by_record[r[4]].append(i)
    preds = [[] for _ in T]
    for i, r in enumerate(T):
        for rec in r[5]:
            later = [k for k in by_record.get(rec, []) if T[k][1] >= r[2]]
            if later: preds[later[0]].append(i)
    graphs, end, member = [], 0, {}
    for i, r in enumerate(T):
        if not graphs or (r[1] > end and not preds[i]): graphs.append([])
        graphs[-1].append(i); end = max(end, r[2])
    threads = len({r[0] for r in T})
    span_sum = work_sum = path_sum = best_sum = 0
    for g in graphs:
        path, back = {}, {}
        for i in g:
            p = max((k for k in preds[i] if k in path), key=lambda k: path[k], default=None)
            path[i] = T[i][2] - T[i][1] + (path[p] if p is not None else 0); back[i] = p
        k = max(path, key=path.get); longest = path[k]
        while k is not None:
            critical[T[k][3]] += T[k][2] - T[k][1]; k = back[k]
        span = max(T[i][2] for i in g) - min(T[i][1] for i in g)
        work = sum(T[i][2] - T[i][1] for i in g)
        span_sum += span; work_sum += work; path_sum += longest; best_sum += min(span, max(longest, work / threads))
        S['graph tasks'].append(len(g)); S['graph us'].append(us(span)); S['graph path us'].append(us(longest)); S['graph work us'].append(us(work))
    ev = sorted([(r[1], 1) for r in T] + [(r[2], -1) for r in T] + [(a, 0), (b, 0)])
    running, last, at = 0, a, collections.Counter()
    for t, d in ev:
        at[min(running, 2)] += t - last; last = t; running += d
    for r in T:
        total[r[3]] += r[2] - r[1]; counts[r[3]] += 1
    S['step us'].append(us(b - a)); S['tasks'].append(len(T)); S['graphs'].append(len(graphs)); S['threads'].append(threads)
    S['work us'].append(us(work_sum)); S['in graphs us'].append(us(span_sum)); S['outside graphs us'].append(us(b - a - span_sum))
    S['critical path us'].append(us(path_sum)); S['no task runs us'].append(us(at[0])); S['one task runs us'].append(us(at[1])); S['two or more us'].append(us(at[2]))
    S['step at best us'].append(us(b - a - span_sum + best_sum))
n = len(steps)
print(f'{n} steps (a step: one call of PhysicsUpdatePhase0), middle values not means where one number is given')
for k, v in S.items():
    v = sorted(v); print(f'  {k:22s} mean {mean(v):8.1f}   middle {v[len(v) // 2]:8.1f}   ({len(v)})')
for title, c in (('task time by run function', total), ('time on the critical paths', critical)):
    print(f'{title}, us a step:')
    for f, t in c.most_common(14):
        print(f'  {us(t) / n:7.1f}  {counts[f] / n:6.1f} tasks  {f:08x} {names.get(f, "")[:80]}')
