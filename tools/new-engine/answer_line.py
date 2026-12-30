"""The time line of one physics question, from the game's task that asks to our reader's last record (/answer_trace). answer_line.py out.json [seconds]   |   answer_line.py show out.json
Run at the speed that counts, with the ways under test already set (/test_delay?question_ways=). All times are one clock of the processor; middle values with 10 % and 90 %."""
import json, sys, time, urllib.request, statistics as st
v = sys.argv; get = lambda p: json.loads(urllib.request.urlopen('http://127.0.0.1:7777' + p, timeout=30).read())
if v[1] != 'show':
    get('/answer_trace?on=1'); time.sleep(float(v[2]) if len(v) > 2 else 4); get('/stats'); time.sleep(.5); j = get('/answer_trace'); s = get('/status'); get('/answer_trace?on=0'); json.dump({'trace': j, 'fps': s['fps_5s']}, open(v[1], 'w'))
j = json.load(open(v[2] if v[1] == 'show' else v[1])); T = j['trace']
Q = sorted((q for q in T['questions'] if q.get('first')), key=lambda q: q['made']); A = sorted(T['asks'], key=lambda a: a['begin']); R = []
for r in sorted(T['reads'], key=lambda r: r['done']):
    q = next((q for q in reversed(Q) if q['told'] <= r['done'] and q['made'] < r['waited']), None)
    a = q and next((a for a in reversed(A) if a['begin'] <= q['made']), None)
    if q and a and q['made'] - a['begin'] < 3e6 and r['done'] - q['made'] < 2e7: R.append(dict(r, **{k: q[k] for k in ('made', 'taken', 'popped', 'recorded', 'sent', 'done', 'told', 'card_first', 'card_end', 'jobs')}, q_done=q['done'], r_done=r['done'], begin=a['begin'], asked=a['end']))
if not R: sys.exit('no whole step in the recording (%d questions, %d asks, %d reads)' % (len(Q), len(A), len(T['reads'])))
def row(n, f): x = sorted(f(r) / 1000 for r in R); print(f"LINE {n:66s} {st.median(x):7.0f} us  ({x[len(x) // 10]:.0f} to {x[len(x) * 9 // 10]:.0f})")
print(f"LINE {len(R)} steps, {j['fps']:.0f} fps, jobs {st.median(r['jobs'] for r in R):.0f}, hits: rays {st.median(r['rays'] for r in R):.0f}, boxes {st.median(r['boxes'] for r in R):.0f}, items {st.median(r['items'] for r in R):.0f}")
row('the game records the question (task begins -> its submit)', lambda r: r['made'] - r['begin'])
row('submit -> our resolver takes it', lambda r: r['taken'] - r['made'])
row('-> the question thread sees "go"', lambda r: r['popped'] - r['taken'])
row('-> the last jobs recorded', lambda r: r['recorded'] - r['popped'])
row('-> on the queue (end of command buffer, submit)', lambda r: r['sent'] - r['recorded'])
row('-> the card is done and our thread knows', lambda r: r['q_done'] - r['sent'])
row("   of it the card's work", lambda r: r['card_end'] - r['card_first'])
row('-> the game is told (label written)', lambda r: r['told'] - r['q_done'])
row('-> the reader sees the label', lambda r: r['waited'] - r['told'])
row('-> reader: rays', lambda r: r['rays_done'] - r['waited'])
row('-> reader: boxes', lambda r: r['boxes_done'] - r['rays_done'])
row('-> reader: items', lambda r: r['r_done'] - r['boxes_done'])
row('ALL: task begins -> the answer is in the game', lambda r: r['r_done'] - r['begin'])
print('LINE the next step:')
row("asking task's end -> collect task begins (negative: before)", lambda r: r['collect'] - r['asked'])
row('collect task begins -> the reader runs', lambda r: r['enter'] - r['collect'])
row('the reader waits for the card', lambda r: r['waited'] - r['enter'])
row('the reader turns the hits into records', lambda r: r['r_done'] - r['waited'])
row('collect task begins -> answer in the game (what the step pays)', lambda r: r['r_done'] - r['collect'])
