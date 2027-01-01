"""The hook table of the renderer, as the program would read it, checked without the game.

The table (port/arico/binding/data/CUSA03627.hooks.json) is all or nothing: when the bytes at one hook's address are not the expected
ones, no hook is installed and the game restarts in a loop. So nothing else may change the bytes at a hook before the hooks go in.

  python port/tools/migration/hook_table.py            the counts, and what differs from the committed baseline (exit code 1 when something does)
  python port/tools/migration/hook_table.py --write    writes the baseline (port/tests/data/arico_hooks.json): only after a change on purpose

The baseline holds every hook with its address, mode, handler and expected bytes: a wrong address or a swapped handler still is a table
that reads well, so only the comparison shows it.
"""
import argparse
import json
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import cppscan  # noqa: E402

PORT = Path(__file__).resolve().parents[2]
BASELINE = PORT / 'tests/data/arico_hooks.json'
JUMP = 5  # bytes every hook and every fix of probe.c overwrites at least
MODES = ('call', 'mid', 'count', 'args', 'snap', 'replace')
REPLACING = ('call', 'replace')  # our function runs in the place of the game's


class Hook:
    def __init__(self, item, base):
        self.name = item.get('name', '')
        self.address = int(item['game_address'], 16) - base + cppscan.IMAGE_BASE if 'game_address' in item else int(item['offset'], 16) + cppscan.IMAGE_BASE
        self.mode = item.get('mode', 'count')
        self.handler = item.get('handler')
        self.expect = item.get('expect')

    @property
    def end(self):
        return self.address + max(JUMP, len(self.expect or '') // 2)


class Table:
    def __init__(self, port=PORT):
        self.port = Path(port)
        self.path = self.port / 'arico/binding/data/CUSA03627.hooks.json'
        data = json.loads(cppscan.read(self.path))
        self.hooks = [Hook(item, int(data.get('image_base', '0x1000000'), 16)) for item in data['hooks']]

    def counts(self):
        c = Counter(h.mode for h in self.hooks)
        return {'all': len(self.hooks), **{m: c[m] for m in MODES if c[m]}}

    def shared(self):
        """{address: names in the order of the table} of the addresses with more than one hook."""
        at = defaultdict(list)
        for h in self.hooks:
            at[h.address].append(h.name)
        return {f'{a:#010x}': names for a, names in sorted(at.items()) if len(names) > 1}

    def too_close(self):
        """Hooks at different addresses where the jump of the first runs into the second."""
        order = sorted({h.address: h for h in self.hooks}.values(), key=lambda h: h.address)
        return [(a.name, b.name) for a, b in zip(order, order[1:]) if b.address < a.address + JUMP]

    def hit_by(self, start, end):
        """Hooks whose checked bytes overlap [start, end)."""
        return [h for h in self.hooks if h.address < end and start < h.end]

    def each(self):
        """{name: what the table says about it}, in the order of the table."""
        return {h.name: {'address': f'{h.address:#010x}', 'mode': h.mode, 'handler': h.handler, 'expect': h.expect} for h in self.hooks}

    def baseline(self):
        return {'counts': self.counts(), 'shared': self.shared(), 'hooks': self.each()}


def as_text(baseline):
    """One line for every count, address and hook, so that git shows a change of one hook as one line."""
    return '{\n' + ',\n'.join(f' {json.dumps(part)}: {{\n' + ',\n'.join(f'  {json.dumps(k)}: {json.dumps(v)}' for k, v in entries.items()) + '\n }'
                              for part, entries in baseline.items()) + '\n}\n'


def differences(now, committed):
    """One line of text for every count, address and hook that is not as committed."""
    return [f'{part} {k}: baseline {committed.get(part, {}).get(k)}, now {now[part].get(k)}'
            for part in now for k in {**now[part], **committed.get(part, {})} if now[part].get(k) != committed.get(part, {}).get(k)]


def handler_names(sources):
    """Every handler name the program knows: the texts in the FindHandler functions (FindDrawHandler, FindCopyHandler, ... too)."""
    out = set()
    for s in sources:
        for name, start, end in s.functions:
            if re.fullmatch(r'Find\w*Handler', name):
                out |= set(re.findall(r'"([^"\n]+)"', s.code[start:end]))
    return out


def names_used(sources):
    """{hook name: file} of the hooks the code asks for by name: every name in the argument, also of OriginalEntry(second ? "B" : "A")."""
    calls = ((m.group(1), s.name) for s in sources for m in re.finditer(r'\b(?:OriginalEntry|CallOriginal\w*)\(([^;,()]*)', s.code))
    return {name: file for argument, file in calls for name in re.findall(r'"([^"]+)"', argument)}


# --- the game fixes in probe.c ---------------------------------------------------------------------------------------------------------

ADDRESS = re.compile(r'\b0x[0-9a-fA-F]{6,7}\b')


class Installer:
    """One install_* function of probe.c: when it runs, and every game address in it (its own and those of the file it names)."""

    def __init__(self, name, before_hooks, addresses):
        self.name, self.before_hooks, self.addresses = name, before_hooks, addresses


def installers(port=PORT):
    port = Path(port)
    s = cppscan.Source(port / 'src/probe.c')
    bodies = {name: s.code[start:end] for name, start, end in s.functions}
    inside = [(start, end) for _, start, end in s.functions]
    known = defaultdict(set)  # file-level names with an address in their value
    for path in (port / 'src/probe.c', port / 'src/input_timing.h'):
        if not path.is_file():
            continue
        code = cppscan.without_comments(cppscan.read(path))
        spans = inside if path.name == 'probe.c' else []
        for m in re.finditer(r'\b(\w+)\s*(?:\[\w*\])?\s*=\s*(\{[^;]*\}|0x[0-9a-fA-F]+)\s*(?=[;,}])', code):
            if not any(a <= m.start() <= b for a, b in spans):
                known[m.group(1)] |= {int(x, 16) for x in ADDRESS.findall(m.group(2))}
    main = bodies['main']
    hooks_at = main.index('tlggpu_install_hooks(')
    out = []
    for m in re.finditer(r'\b(install_\w+|patch_tcb_loads)\(segments', main, re.M):
        todo, body = [m.group(1)], ''
        seen = set()
        while todo:  # an installer may call another one (install_physics_carry, install_physics_exact)
            name = todo.pop()
            if name in seen or name not in bodies:
                continue
            seen.add(name)
            body += bodies[name]
            todo += re.findall(r'\b(install_\w+)\(segments', bodies[name])
        addresses = {int(x, 16) for x in ADDRESS.findall(body)}
        for word in set(re.findall(r'\b[A-Za-z_]\w*\b', body)) & set(known):
            addresses |= known[word]
        out.append(Installer(m.group(1), m.start() < hooks_at,
                             {a + cppscan.IMAGE_BASE for a in addresses if a < 0x3000000}))
    return out


def clashes(table, port=PORT):
    """[(installer, address in probe.c, hook name)]: a game address of a fix that lies in the bytes a hook checks, or right before them."""
    return sorted({(i.name, f'{a:#010x}', h.name) for i in installers(port) for a in i.addresses for h in table.hit_by(a, a + JUMP)})


# --- discs -----------------------------------------------------------------------------------------------------------------------------

def accepted_discs(port=PORT):
    """The serials for which the program hands out the built-in table."""
    s = cppscan.Source(Path(port) / 'arico/binding/native_builtin_data.cpp')
    return set(re.findall(r'"(CUSA\d{5})"', s.code))


def listed_discs(port=PORT):
    """{place: serials} of every list of supported discs in the launcher and the patch script."""
    out = {}
    for name, pattern in (('launcher/tlg_run.py', r'LANGUAGES_BY_TITLE\s*=\s*\{(.*?)\n\}'), ('launcher/userdata.py', r'SERIALS\s*=\s*([^\n]*(?:\n[^\n)\]}]*)*?[)\]}])'),
                          ('scripts/tlg_patches.py', r'TITLE_IDS\s*=\s*\{(.*?)\}')):
        path = Path(port) / name
        if path.is_file():
            m = re.search(pattern, cppscan.read(path), re.S)
            out[name] = set(re.findall(r'CUSA\d{5}', m.group(1))) if m else set()
    return out


def embedded_table(port=PORT):
    """The table the build puts into the program (TLG_VKB_HOOKS_PATH)."""
    text = cppscan.read(Path(port) / 'gpu/CMakeLists.txt')
    m = re.search(r'TLG_VKB_HOOKS_PATH="\$\{PORT_DIR\}/([^"]+)"', text)
    return Path(port) / m.group(1) if m else None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', default=PORT, help='another port folder')
    ap.add_argument('--write', action='store_true')
    args = ap.parse_args(argv)
    table = Table(args.port)
    now = table.baseline()
    if args.write:
        BASELINE.write_text(as_text(now), encoding='utf-8', newline='\n')
        print(f'wrote {BASELINE}')
    print('hooks:', ', '.join(f'{k} {v}' for k, v in now['counts'].items()), f"; {len(now['shared'])} addresses with more than one hook")
    wrong = differences(now, json.loads(cppscan.read(BASELINE)))
    wrong += [f'{first} writes into the start of {second}' for first, second in table.too_close()]
    print(''.join(f'{line}\n' for line in wrong), end='')
    return bool(wrong)


if __name__ == '__main__':
    sys.exit(main())
