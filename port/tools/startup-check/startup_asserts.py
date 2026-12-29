"""What startup_check.py asserts on a finished run. Pure functions over the log lines and the backend's counters: no game, no
Windows calls, so port/tests/test_startup_check.py runs them on sample logs. Every check is a dict(check, ok, detail)."""
import re

HOOKS = re.compile(r'guest hooks: (\d+) installed, (\d+) failed')
PICTURE = re.compile(r'^Picture: (\d+x\d+) on screen, rendered at (\d+x\d+); anti-aliasing (.+?); frame generation (.+?); (.+)$')
FPS = re.compile(r'Frame stats: ([\d.]+) FPS')
DARK = re.compile(r'\b(?:dark|bright) frame \d+:')
BAD = re.compile(r'\b(failed|unusable|rejected|could not be|cannot be)\b', re.I)
CRASH = re.compile(r'Fault: exception|device lost|DEVICE_LOST|Lua: (?:fun )?error|out of memory', re.I)
# a zero count, or a line that only names the thing: `0 failed`, `failed: 0`, `failed=0`
ZERO = re.compile(r'\b0 (?:\w+ ){0,2}(?:failed|unusable|rejected)\b|\b(?:failed|unusable|rejected)[:=]? ?0\b', re.I)
STAT_LINES = ('Picture:', 'GPU memory:', 'RAM stats:', 'CPU stats:', 'Frame stats:')
GUARDS_READY = ('Re-init lock: ready', 'Bind guard: ready (fix)')
GUARD_OUT = re.compile(r'unavailable \(code signature mismatch|Async guard: .*left out')
DISTURBED = re.compile(r'not in front|another window (?:covers|came over)')
SCREEN_DARK = 12    # mean brightness of a black or broken picture (the limit of scene_check.py)


def check(name, ok, detail=''):
    return {'check': name, 'ok': bool(ok), 'detail': str(detail)}


def bad_lines(lines, allowed=()):
    """Lines with a fault word that is not a zero count and not one of the known harmless texts."""
    allowed = [re.compile(a) for a in allowed]
    found = []
    for line in lines:
        if CRASH.search(line) or BAD.search(ZERO.sub('', line)):
            if not any(a.search(line) for a in allowed):
                found.append(line)
    return found


def last_picture(lines):
    """The fields of the last Picture line: dict(screen, render, aa, fg, engine), or None."""
    for line in reversed(lines):
        if m := PICTURE.match(line):
            return dict(zip(('screen', 'render', 'aa', 'fg', 'engine'), m.groups()))
    return None


def check_picture(lines, want, name='picture'):
    """`want`: any of screen, render, aa, fg."""
    got = last_picture(lines)
    if got is None:
        return check(name, False, 'no Picture line')
    wrong = [f'{k}: asked {v}, got {got[k]}' for k, v in want.items() if got[k] != v]
    if got['engine'] != 'new engine':
        wrong.append(f'engine: {got["engine"]}')
    return check(name, not wrong, '; '.join(wrong) or f'{got["render"]} {got["aa"]}, frame generation {got["fg"]}')


def check_sizes(lines, screen, render):
    """Every Picture line of the run, not only the last: on screen at `screen`, rendered at `render`."""
    seen = {(m[1], m[2]) for line in lines if (m := PICTURE.match(line))}
    return check('on-screen and render size', seen == {(screen, render)},
                 f'asked {screen} rendered at {render}, got ' + (', '.join(f'{s} rendered at {r}' for s, r in sorted(seen)) or 'no Picture line'))


def find(tree, path):
    """The value at the end of `path` ('upscale.unusable') anywhere in the counters; None when it is not there."""
    keys = path.split('.')

    def follow(node):
        for key in keys:
            if not isinstance(node, dict) or key not in node:
                return None
            node = node[key]
        return node

    def walk(node):
        if isinstance(node, dict):
            if (hit := follow(node)) is not None:
                return hit
            node = list(node.values())
        for child in node if isinstance(node, list) else ():
            if (hit := walk(child)) is not None:
                return hit
        return None
    return walk(tree)


def check_counter(tree, path, op, want, before=None):
    """op: '==', '>', 'same as' (want is then another counter's path), or 'still' / 'grows': against `before`, the counters when
    the standing still began (for counts that menus and loads raise too). A group of counts is their sum."""
    def total(of, name):
        value = find(of, name)
        return sum(value.values()) if isinstance(value, dict) else value
    got = total(tree, path)
    other = total(tree, want) if op == 'same as' else total(before, path) if op in ('still', 'grows') else want
    ok = got is not None and other is not None and (got > other if op in ('>', 'grows') else got == other)
    asked = f'{op}, was {other}' if op in ('still', 'grows') else f'{op} {want}'
    return check(f'counter {path}', ok, f'{"not reported" if got is None else got} (asked: {asked})')


def check_lines(lines, wanted, unwanted=(), where='log'):
    result = []
    for pattern in wanted:
        hit = next((line for line in lines if re.search(pattern, line)), None)
        result.append(check(f'{where} has /{pattern}/', hit, (hit or 'no such line')[:200]))
    for pattern in unwanted:
        hit = next((line for line in lines if re.search(pattern, line)), None)
        result.append(check(f'{where} has no /{pattern}/', hit is None, (hit or 'none')[:200]))
    return result


def fps_values(lines):
    return [float(m[1]) for line in lines if (m := FPS.search(line))]


def check_fps(lines, cap, share=0.02):
    """The middle FPS second within `share` of the cap."""
    values = sorted(fps_values(lines))
    if not values:
        return check(f'FPS at the cap {cap}', False, 'no Frame stats lines')
    middle = values[len(values) // 2]
    return check(f'FPS at the cap {cap}', abs(middle - cap) <= cap * share, f'middle {middle:.1f} of {len(values)} s')


def check_guards(lines):
    """The game code guards of src/probe.c are in place, every one of them."""
    wrong = [f'no "{text}"' for text in GUARDS_READY if text not in lines]
    wrong += [line[:160] for line in lines if GUARD_OUT.search(line)]
    return check('guards', not wrong, '; '.join(wrong[:4]))


def check_every_run(lines, steady, quit_code, hooks_wanted, allowed=()):
    """What holds for every line. `hooks_wanted`: the number of hooks (tests/data/arico_hooks.json). `steady`: the lines from the scene's settled start until the quit."""
    hooks = [m for line in lines if (m := HOOKS.search(line))]
    result = [
        check('hooks', hooks and all(int(m[1]) == hooks_wanted and int(m[2]) == 0 for m in hooks),
              (hooks[0][0] if hooks else 'no guest hooks line') + f' (asked: {hooks_wanted}, 0 failed)'),
        check_guards(lines),
        check('engine is Arico', any(line.startswith('Renderer: engine-to-Vulkan backend (Arico Engine)') for line in lines)
              and any(PICTURE.match(line) and line.endswith('; new engine') for line in lines), ''),
    ]
    bad = bad_lines(lines, allowed)
    result.append(check('no fault words', not bad, ' | '.join(line[:200] for line in bad[:4]) + (f' (+{len(bad) - 4})' if len(bad) > 4 else '')))
    watched = any('dark frame monitor on' in line or re.search(r'dark frame monitor: \d+ frames', line) for line in lines)
    dark = [line for line in steady if DARK.search(line)]
    result.append(check('no dark or bright frames', watched and not dark, 'the monitor did not start' if not watched else ' | '.join(dark[:2])))
    missing = [text for text in STAT_LINES if not any(line.startswith(text) for line in lines)]
    result.append(check('stat lines', not missing, f'missing: {", ".join(missing)}' if missing else ''))
    result.append(check('no reload while standing still', not any('blocking overlay started' in line for line in steady), ''))
    asked = any('Quit: requested (window)' in line for line in lines)
    saved = any('Lua: quit: config saved true' in line for line in lines)
    forced = any('did not finish in 10 s' in line for line in lines)
    result.append(check('clean quit', quit_code == 0 and asked and saved and not forced,
                        f'exit code {quit_code}, asked {asked}, saved {saved}' + (', closed by the 10 s limit' if forced else '')))
    return result


def check_mute(settings_line_ok, ini_after, peaks, game_level):
    """Muted: our tlg.ini was the one read, it still says so after the run, and Windows' own meter saw no sound from the process.
    `game_level`: the game did hand over sound (its level before the mute), so the zero means something."""
    heard = [p for p in peaks if p is not None]
    ok = settings_line_ok and ini_after.get('audio_mute') == '1' and (not heard or max(heard) == 0.0)
    meter = f'Windows meter peak {max(heard):.4f} in {len(heard)} readings' if heard else 'no Windows sound session seen'
    return check('muted', ok, f'{meter}; game level before the mute: {game_level}')


def judge(checks, known_faults=()):
    """'pass', 'known fault' (only checks a known fault names fail), 'not judged' (only: another window stood before the game)
    or 'fail'. A known fault that no longer shows is noted as
    a check that fails, so the mark is taken out instead of hiding a later break."""
    failing = [c for c in checks if not c['ok']]
    for fault in known_faults:
        hits = [c for c in failing if c['check'] == fault['check'] and re.search(fault['detail'], c['detail'])]
        if not hits:
            checks.append(check(f'known fault still there: {fault["text"]}', False, 'it did not show: take the mark out of the table'))
        for c in hits:
            c['known'] = fault['text']
    failing = [c for c in checks if not c['ok'] and not c.get('known')]
    if not failing:
        return 'known fault' if any(c.get('known') for c in checks) else 'pass'
    disturbed = [c for c in failing if DISTURBED.match(c['detail'])]
    # never in the scene: then what the scene should have shown is missing for the same reason
    early = any(c['check'] == 'scene' for c in disturbed)
    return 'not judged' if disturbed and (early or len(disturbed) == len(failing)) else 'fail'
