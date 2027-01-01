"""Start-up settings test (Windows): starts the built game once for each line of the settings table (startup_table.py), goes
through the title and the main menu into the Garden, stands still, takes a picture, makes the line's live changes, quits as a
player does, and checks the log and the backend's counters (startup_asserts.py).

    py tools/startup-check/startup_check.py --short              the short set
    py tools/startup-check/startup_check.py                      every line (the static ones checked, the owner's ones listed)
    py tools/startup-check/startup_check.py --lines 2,42,58-59
    py tools/startup-check/startup_check.py --list               what each line does, without starting anything

It never builds: it FAILS when out/tlg-probe.exe is older than an engine source (the picture gate's rule). Build only while holding the game lock.
With --base COMMIT it tests the program built from that commit's engine although the sources went on: the program must then be older than
every engine file changed since that commit (committed or not), newer than all others, and stay the same file until the end; the summary
says so. The launcher and the scripts it runs are always the current ones.

Every run is full screen at this PC's own size, the picture gate's (tools/vkb-sweep/gate.py SIZE), and the check of the Picture line
fails any other size; only a Quality row pick renders below it. Lines about another output size are not started and are listed as
"held back" (they count neither as passed nor as failed) unless --other-sizes.

Python needs Pillow (out/devenv has it). Each run writes <out>/<time>/<line>/: result.json, run.log (the game's log), tlg.ini
as it was after the run, counters-*.json and the pictures; summary.txt and summary.json are for all lines. The exit code is
0 only when every line passed; a line that shows a fault the table already knows counts as not passed unless --known-ok.
"not judged" means someone's window stood before the game and nothing else was wrong: run that line again.

The game always runs muted, with its own settings and saves in <out>/data and <out>/config: the player's tlg.ini, launcher
settings and saves are never written (the launcher settings are read for the game folder's place). One game at a time: each
run takes the lock folder --lock and gives it back; only the game this script started is ever ended, and it is always ended before the lock goes back."""
import argparse
import json
import os
import shutil
import subprocess
import sys
import time
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import startup_asserts as asserts  # noqa: E402
import startup_game as game  # noqa: E402
import startup_table as table  # noqa: E402

SETTLE_S = 5        # after a load or a live change: the fade and the switch itself are not judged as standing still
LOAD_S = 240
TITLE_S = game.TITLE_S
QUALITY_STEADY_S = 5     # a line that upscales stays no longer than its proof needs (owner's rule: tests here run with DLAA)
VENDOR = ('tlg_dlss.dll', 'nvngx_dlss.dll', 'nvngx_dlssg.dll', 'nvngx_dlssd.dll', 'libxess.dll')
HOOKS = json.loads((game.PORT / 'tests' / 'data' / 'arico_hooks.json').read_text(encoding='utf-8'))['counts']['all']
# Lines with a fault word that are no fault. Each one: why.
HARMLESS = ()
SOURCES = ('src', 'gpu', 'arico', 'platform', 'ui', 'app', 'tools/shader-build')      # what the program is built from, as in gate.py's newer_sources


def say(text):
    print(f'{time.strftime("%H:%M:%S")} {text}', flush=True)


def changed_since(commit):
    """The engine files that differ from `commit` now, new ones too, the libraries of others left out."""
    def git(*args):
        return subprocess.run(['git', '-C', str(game.PORT), *args, '--', *SOURCES], capture_output=True, text=True, check=True).stdout.splitlines()
    names = git('diff', '--name-only', '--no-renames', '--relative', commit) + git('ls-files', '--others', '--exclude-standard')
    return [game.PORT / name for name in names if 'third_party' not in Path(name).parts]


def not_the_base(built, newer, changed):
    """Why a program built at `built` is not exactly the base's engine, or None. `newer`: the sources newer than it; `changed`: the
    files that differ from the base."""
    same = [str(p) for p in map(Path, newer) if p not in changed]
    inside = [str(p) for p in changed if not p.exists() or p.stat().st_mtime <= built]
    if same:
        return f'older than {same[0]}, a source of that commit'
    return f'the later change of {inside[0]} may be in it' if inside else None


def build_proof(base=None):
    """That the program is this worktree's own and no engine source is newer than it (`base`: no source of that commit, and
    no later change is in it): (dict, problem or None)."""
    if not game.PROBE.exists():
        return {}, f'{game.PROBE} is missing: build first'
    stat = game.PROBE.stat()
    commit = subprocess.run(['git', '-C', str(game.PORT), 'log', '-1', '--format=%h', base or 'HEAD', '--', *SOURCES], capture_output=True, text=True).stdout.split()
    proof = {'exe': str(game.PROBE), 'bytes': stat.st_size, 'built': time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(stat.st_mtime)),
             'mtime': stat.st_mtime, 'last engine commit': commit[0] if commit else '?'}
    newer = game.newer_sources()
    if base:
        changed = changed_since(base)
        if problem := not_the_base(stat.st_mtime, newer, changed):
            return proof, f'{game.PROBE} is not the engine of {base}: {problem}'
        proof['base'] = f'the engine of {base}; the {len(changed)} engine file(s) changed since are NOT in it'
    elif newer:
        return proof, f'{game.PROBE} is older than {len(newer)} engine source(s), first {newer[0]}: build again, holding the game lock'
    missing = [name for name in VENDOR if not (game.OUT / name).exists()]
    if missing:
        return proof, f'missing next to the program: {", ".join(missing)} (the DLSS and XeSS lines would test something else)'
    return proof, None


def texture_pack(owner):
    """The first installed pack folder of the player (an index.txt inside), or None."""
    root = Path(owner.get('texpack_dir') or 'nowhere')
    return next((p.name for p in sorted(root.glob('*')) if (p / 'index.txt').is_file()), None)


def discs():
    """Line 62: the unit tests of the accepted discs. No other disc is started."""
    done = subprocess.run([sys.executable, '-m', 'unittest', 'discover', '-s', 'tests', '-p', 'test_arico_discs.py'], cwd=game.PORT, capture_output=True, text=True)
    last = (done.stderr.strip().splitlines() or ['no output'])[-1]
    return [asserts.check('test_arico_discs.py', done.returncode == 0 and last.startswith('OK'), last)]


STATIC = {'discs': discs}


class Run:
    """One start of the game and what was seen of it."""

    def __init__(self, line, run, folder, root, owner, owns_steady_s):
        self.line, self.run, self.folder, self.root, self.owner = line, run, folder, root, owner
        self.steady_s = run.get('steady_s', QUALITY_STEADY_S if table.upscales(run) else owns_steady_s)
        self.checks, self.notes, self.pictures, self.steady, self.peaks = [], [], [], [], []
        self.pack = texture_pack(owner)
        folder.mkdir(parents=True)

    def ini(self, values):
        return {k: (self.pack or 'missing') if (k, v) == ('texture_pack', 'first') else v for k, v in values.items()}

    def private(self):
        """The data and config folder of this run, filled."""
        ini, settings = {**game.BASE_INI, **self.ini(self.run['ini'])}, dict(self.run.get('settings', {}))
        if self.run.get('preset') == 'deck':
            sys.path.insert(0, str(game.PORT / 'launcher'))
            import preset_share
            ini.update(preset_share.DECK_INI)
            settings.update(preset_share.DECK_SETTINGS, debug_flags={k: True for k in preset_share.DECK_FLAGS})
        kind = self.run.get('data', 'shared')
        data = self.root / ('data' if kind == 'shared' else 'data-empty')
        if kind == 'empty':
            shutil.rmtree(data, ignore_errors=True)
        elif kind == 'last empty' and not data.exists():
            raise RuntimeError('needs the user folder line 58 leaves: run --lines 58-59')
        config = self.root / 'config'
        game.write_private(data, config, self.owner, settings, ini)
        return data, config

    def stand(self, g, name, seconds, want, since):
        """Stands still for `seconds`, takes the picture and the counters, and checks `want`. `since`: the log line it begins at."""
        first, before = len(g.seen), g.counters()
        end = time.monotonic() + seconds
        while time.monotonic() < end and g.alive():
            g.wait(min(2, max(0.1, end - time.monotonic())))
            self.peaks.append(game.sound_peak(g.pid))
        if not g.alive():
            self.checks.append(asserts.check(f'{name}: the game still runs', False, 'it ended by itself'))
            return
        missing = [w for w in want.get('lines', ()) if not asserts.check_lines(g.lines[since:], [w])[0]['ok']]
        if missing:       # some of these the game writes only every so many seconds
            g.wait(20, lambda _: all(c['ok'] for c in asserts.check_lines(g.lines[since:], missing)), len(g.seen))
        slug = f'{len(self.pictures) + 1}-{"".join(c if c.isalnum() else "-" for c in name)}'
        counters = g.counters()
        (self.folder / f'counters-{slug}.json').write_text(json.dumps(counters, indent=1), encoding='utf-8')
        self.steady.append((first, len(g.poll())))       # before the picture: it may bring the window to the front
        size, mean = g.picture(self.folder / f'{slug}.jpg')
        self.pictures.append(f'{slug}.jpg {size} brightness {mean}')
        self.checks.append(asserts.check(f'{name}: picture', mean is not None and mean > asserts.SCREEN_DARK, f'{size}, brightness {mean}'))
        lines, new = g.lines, g.lines[since:]
        if 'picture' in want:
            found = asserts.check_picture(lines, want['picture'])
            self.checks.append({**found, 'check': found['check'] if since == 0 else f'{name}: picture line'})
        found = asserts.check_lines(new, want.get('lines', ()), want.get('not_lines', ()))
        found += [asserts.check_counter(counters, *c, before=before) for c in want.get('counters', ())]
        if 'fps' in want:
            found.append(asserts.check_fps(lines[first:], want['fps']))
        self.checks += [{**c, 'check': f'{name}: {c["check"]}'} for c in found]
        values = sorted(asserts.fps_values(lines[first:]))
        self.notes.append(f'{name}: middle FPS {values[len(values) // 2]:.0f}' if values else f'{name}: no FPS')

    def step(self, g, step):
        since = len(g.poll())
        if why := g.front():
            self.checks.append(asserts.check(f'{step["name"]}: in front', False, why))
            return
        if 'jump' in step:
            at, why = g.enter(*step['jump'], 0, LOAD_S, jump=True)
            if at is None:
                self.checks.append(asserts.check(f'{step["name"]}: scene', False, why))
                return
        elif 'lua' in step:
            g.run_lua(step['lua'])
        else:
            g.change_ini(self.ini(step['ini']))
            took = g.wait(10, lambda l: l.startswith('Settings: reloaded'), since)
            self.checks.append(asserts.check(f'{step["name"]}: settings reloaded', took is not None, ''))
        g.wait(SETTLE_S)
        switched = [l for l in g.lines[since:] if asserts.DARK.search(l)]
        if switched and 'jump' not in step:
            self.notes.append(f'{step["name"]}: {len(switched)} dark or bright frame(s) in the {SETTLE_S} s of the switch, not judged')
        self.stand(g, step['name'], step['wait'], step['want'], since)

    def play(self):
        data, config = self.private()
        code, g = None, None
        try:
            with game.Game(self.folder, data, config, self.run.get('env', {})) as g:
                self.env = g.env
                stage, area = self.run.get('scene', table.GARDEN)
                at, why = g.enter(stage, area, self.run.get('title_s', TITLE_S), LOAD_S)
                self.notes.append(f'in the scene after {time.monotonic() - g.started:.0f} s' if at is not None else 'never in the scene')
                self.checks.append(asserts.check('scene', at is not None, why or f'{stage} {area}'))
                if at is not None:
                    g.wait(SETTLE_S)
                    self.stand(g, 'start', self.steady_s, self.run['want'], 0)
                    for step in self.run['steps']:
                        if g.alive():
                            self.step(g, step)
                code = g.quit()
        finally:        # the game is closed here, also after an error
            if g and g.log and g.log.exists():
                g.poll()
                shutil.copy2(g.log, self.folder / 'run.log')
            shutil.copy2(data / 'tlg.ini', self.folder / 'tlg.ini')
        lines = g.lines
        steady = [line for first, last in self.steady for line in lines[first:last]]
        self.checks += asserts.check_every_run(lines, steady, code, HOOKS, HARMLESS)
        self.checks.append(asserts.check_sizes(lines, *table.sizes(self.run)))
        exe = getattr(g, 'exe', None)
        self.checks.append(asserts.check("the program is this worktree's", exe and exe.lower() == str(game.PROBE).lower(), exe))
        settings_line = f'Settings: {data / "tlg.ini"}'.replace('\\', '/').lower()
        own_ini = any(line.replace('\\', '/').lower() == settings_line for line in lines)
        levels = [line.split('peaks', 1)[1].strip() for line in lines if line.startswith('Audio stats port') and 'peaks' in line]
        self.checks.append(asserts.check_mute(own_ini, game.read_ini(data / 'tlg.ini'), self.peaks, (levels or ['not reported'])[-1]))


def do_line(line, args, root, folder, owner, proof):
    """Every run of one line, as result dicts."""
    results = []
    for i, run in enumerate(line['runs']):
        name = f'{line["n"]:02d}' + ('abc'[i] if len(line['runs']) > 1 else '')
        result = {'line': name, 'text': line['text'], 'folder': str(folder / name), 'log': str(folder / name / 'run.log'), 'why': line['why']}
        begun = time.monotonic()
        one = None
        try:
            with game.GameLock(args.lock, f'startup-check line {name}', args.lock_wait, say):
                begun = time.monotonic()
                now, problem = build_proof() if not args.base else (proof, None)
                if args.base and game.PROBE.stat().st_mtime != proof['mtime']:
                    problem = 'the program was built again: it is no longer the engine this run began with'
                if problem:
                    raise RuntimeError(problem)
                if now['mtime'] != proof['mtime']:
                    say(f'the program was built again: {now["built"]}')
                    proof.update(now)
                say(f'line {name}: {line["text"]}' + (' [upscaling is on because this line tests it]' if table.upscales(run) else ''))
                one = Run(line, run, folder / name, root, owner, args.steady)
                one.play()
        except Exception as e:  # noqa: BLE001 (one broken run must not end the others; it is a failed line)
            traceback.print_exc()
            if one is None:
                one = Run(line, run, folder / name, root, owner, args.steady)
            one.checks.append(asserts.check('the run itself', False, f'{type(e).__name__}: {e}'))
            result['stop'] = isinstance(e, game.StillRunning)
        result['verdict'] = asserts.judge(one.checks, run.get('known_faults', ()))
        result.update(seconds=round(time.monotonic() - begun), program=proof['built'], checks=one.checks, notes=one.notes, pictures=one.pictures,
                      env=getattr(one, 'env', {}))
        (folder / name / 'result.json').write_text(json.dumps(result, indent=1), encoding='utf-8')
        say(text_of(result))
        results.append(result)
        if result.get('stop'):
            break
    return results


def text_of(result):
    rows = [f'{result["verdict"].upper():11} line {result["line"]} ({result["seconds"]} s): {result["text"]}']
    for c in result['checks']:
        if not c['ok']:
            rows.append(f'    {"known fault" if c.get("known") else "FAILED"} {c["check"]}: {c["detail"]}')
    rows += [f'    {note}' for note in result.get('notes', ())]
    if result['log'] and result['verdict'] != 'pass':
        rows.append(f'    log: {result["log"]}')
    return '\n'.join(rows)


def pick(args):
    known = table.by_number()
    if args.short:
        return [known[n] for n in table.SHORT]
    if not args.lines:
        return list(table.LINES)
    numbers = []
    for part in args.lines.split(','):
        first, _, last = part.partition('-')
        numbers += range(int(first), int(last or first) + 1)
    unknown = [n for n in numbers if n not in known]
    if unknown:
        raise SystemExit(f'no line {unknown[0]} in the table')
    return [known[n] for n in numbers]


def main():
    p = argparse.ArgumentParser(description='Starts the game once per line of the settings table and checks each run.')
    p.add_argument('--short', action='store_true', help='only the short set')
    p.add_argument('--lines', help='numbers, e.g. 2,42,58-59')
    p.add_argument('--list', action='store_true', help='print the table and stop')
    p.add_argument('--out', type=Path, default=os.environ.get('STARTUP_CHECK_OUT'), help='folder for all output (or the variable STARTUP_CHECK_OUT)')
    p.add_argument('--lock', type=Path, help='the one-game-at-a-time lock folder (default: <out>/../../game.lock.d)')
    p.add_argument('--lock-wait', type=int, default=7200, help='seconds to wait for the lock')
    p.add_argument('--steady', type=int, default=20, help='seconds to stand still before the picture')
    p.add_argument('--other-sizes', action='store_true', help="also run the lines about an output size other than this PC's own")
    p.add_argument('--base', metavar='COMMIT', help="test the program built from this commit's engine although the sources went on")
    p.add_argument('--known-ok', action='store_true', help='a known fault does not make the exit code 1')
    args = p.parse_args()
    lines = pick(args)
    if args.list:
        for line in lines:
            print(f'{line["n"]:2} {line["how"]:6} {"short" if line["short"] else "":5} {line["text"]}'
                  + (' [held back: --other-sizes]' if any(map(table.other_size, line.get('runs', ()))) else '')
                  + (f'\n{"":16}{line["why"]}' if line['why'] else ''))
        return 0
    if not args.out:
        p.error('--out is needed: a folder outside the repository')
    root = Path(args.out).resolve()
    if game.PORT.parent in (root, *root.parents):
        p.error('--out must be outside the repository')
    args.lock = args.lock or root.parent.parent / 'game.lock.d'
    folder = root / time.strftime('%m%d-%H%M%S')
    folder.mkdir(parents=True)
    owner = game.owner_settings()
    proof, problem = build_proof(args.base)
    if problem and any(line['how'] == 'auto' for line in lines):
        raise SystemExit(problem)
    say(f'program: {proof}')
    results = []
    for line in lines:
        if line['how'] == 'auto' and not args.other_sizes and any(table.other_size(run) for run in line['runs']):
            results.append({'line': f'{line["n"]:02d}', 'text': line['text'], 'verdict': 'held back', 'seconds': 0, 'checks': [], 'log': '',
                            'why': f'its output size is not {table.W}x{table.H}: --other-sizes runs it'})
            say(text_of(results[-1]))
        elif line['how'] == 'auto':
            results += do_line(line, args, root, folder, owner, proof)
        else:
            checks = STATIC[line['static']]() if line['how'] == 'static' else []
            results.append({'line': f'{line["n"]:02d}', 'text': line['text'], 'verdict': asserts.judge(checks) if checks else 'owner', 'why': line['why'],
                            'seconds': 0, 'checks': checks, 'log': ''})
            say(text_of(results[-1]))
        write_summary(folder, results, proof)
        if results[-1].get('stop'):
            say('stopped: our game could not be closed, the lock stays')
            break
    say(f'summary: {folder / "summary.txt"}')
    return exit_code(results, args.known_ok)


def exit_code(results, known_ok=False):
    """0 only when every line that ran passed. The owner's and the held back lines are named in the summary and do not count."""
    idle = {'owner', 'held back'}
    good = {'pass', *idle, *(['known fault'] if known_ok else [])}
    return 0 if any(r['verdict'] not in idle for r in results) and all(r['verdict'] in good for r in results) else 1


def write_summary(folder, results, proof):
    count = {v: sum(r['verdict'] == v for r in results) for v in ('pass', 'fail', 'known fault', 'not judged', 'held back', 'owner')}
    head = [f'program {proof["exe"]}, built {proof["built"]}, {proof["bytes"]} bytes; last engine commit {proof["last engine commit"]}' + (f' ({proof["base"]})' if 'base' in proof else ''),
            ', '.join(f'{n} {v}' for v, n in count.items()), '']
    text = '\n'.join(head + [text_of(r) + (f'\n    not covered: {r["why"]}' if r['why'] else '') for r in results]) + '\n'
    (folder / 'summary.txt').write_text(text, encoding='utf-8')
    (folder / 'summary.json').write_text(json.dumps({'program': proof, 'count': count, 'results': results}, indent=1), encoding='utf-8')


if __name__ == '__main__':
    sys.exit(main())
