"""Which parts of the game's code the renderer leaves out, and which fixes sit in there and so never run.

A fix in the game's code (a guard of probe.c, a game time hook) only helps when the game's code runs. The renderer takes over in two ways:
  - a 'mid' hook that does the work itself and goes on further down (returns Global(<address>)): everything between is left out;
  - a 'call' or 'replace' hook that replaces the whole function.
That is how the instance buffer guard, the environment scroll and the pool lookups were lost (commits d98dc82a2, 9aa7edf5e).

  python port/tools/migration/guards.py            the list; exit code 1 when it is not the committed one, or a name in the port is made up by a decompiler
  python port/tools/migration/guards.py --write    writes the baseline (port/tests/data/arico_guards.json): only after a change on purpose
"""
import argparse
import json
import os
import re
import runpy
import struct
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import cppscan  # noqa: E402
import hook_table  # noqa: E402

PORT = Path(__file__).resolve().parents[2]
BASELINE = PORT / 'tests/data/arico_guards.json'
NEAR = 0x4000  # a fix this close after the start of a replaced function may be inside it (the function's end is not known here)
# Ends that are a way out the game takes there as well: what comes before them is not left out
WAY_OUT = {0x01c58e0d: 'the end of the render frame (ViewScan: a frame without a main view)',
           0x01ee8400: 'the end of the instance refresh (InstClaim: no refresh was asked for)'}
LAUNCHER_PATCHES = ('HOR_PLUS_CALL', 'HOR_PLUS_BLOCK', 'GARLIC_SIZE', 'GARLIC_PRO_LEA', 'GUIDE_LIST')  # code only: the other ones change data
FIX_HOOK = re.compile(r'^(?:GameTime|FrameCount)')


def text(address):
    return f'{address:#010x}'


class Guards:
    def __init__(self, port=PORT):
        self.port = Path(port)
        self.sources = cppscan.load_renderer(self.port)
        self.table = hook_table.Table(self.port)
        self.installers = hook_table.installers(self.port)
        self.functions = defaultdict(list)
        self.handlers = {}
        self.shared = {}  # the game addresses the binding headers name (Binding::At)
        for s in self.sources:
            if s.name.startswith('arico/binding/') and s.name.endswith('.h'):
                self.shared.update(cppscan.constants(s))
        for s in self.sources:
            for m in re.finditer(r'\{\s*"([^"\n]+)"\s*,\s*reinterpret_cast<u64>\(\s*&([\w:]+)', s.code):
                self.handlers[m.group(1)] = (s.name, m.group(2).split('::')[-1])
            for name, start, end in s.functions:
                self.functions[name].append((s, start, end))
                if name == 'FindHandler':
                    for m in re.finditer(r'"([^"\n]+)"\s*\)\s*\{?\s*return\s+reinterpret_cast<u64>\(\s*&([\w:]+)', s.code[start:end]):
                        self.handlers[m.group(1)] = (s.name, m.group(2).split('::')[-1])

    def body(self, name, file=None):
        """The code of a function, without comments ('' when there is none), with the address in place of every At::<name>."""
        found = self.functions.get(name, [])
        code = '\n'.join(s.code[a:b] for s, a, b in ([f for f in found if f[0].name == file] or found))
        return re.sub(r'\b(?:Binding::)?At::(\w+)', lambda m: text(self.shared[m.group(1)]) if m.group(1) in self.shared else m.group(0), code)

    def ends(self, name, file, seen=()):
        """The addresses a mid handler goes on at: return Global(<address>), also through a return of another own function in its file."""
        out = set()
        for s, start, end in [f for f in self.functions[name] if f[0].name == file] or self.functions[name]:
            known = {**self.shared, **cppscan.constants(s)}
            for m in re.finditer(r'\breturn\b([^;]*);', s.code[start:end]):
                for word in re.findall(r'\bGlobal\(\s*(?:\w+::)*(\w+)\s*\)', m.group(1)):
                    value = int(word, 16) if word.startswith('0x') else known.get(word)
                    if isinstance(value, int):
                        out.add(value)
                chained = re.match(r'\s*(\w+)\(', m.group(1))
                if chained and chained.group(1) not in (name, 'Global', *seen) and any(f[0].name == file for f in self.functions.get(chained.group(1), [])):
                    out |= self.ends(chained.group(1), file, (*seen, name))
        return out

    def left_out(self):
        """{mid hook: address where the game goes on}, for the hooks that do the work themselves."""
        out = {}
        for h in self.table.hooks:
            if h.mode == 'mid' and h.handler in self.handlers:
                file, name = self.handlers[h.handler]
                ends = {e for e in self.ends(name, file) if h.address < e < h.address + 0x4000 and e not in WAY_OUT}
                if ends:
                    out[h] = max(ends)
        return out

    def in_left_out(self):
        """({hook that leaves code out: other hooks in there}, {(hook that leaves code out, installer): addresses in there})"""
        hooks, fixes = {}, {}
        for h, end in self.left_out().items():
            inside = [o.name for o in self.table.hooks if h.address < o.address < end]
            if inside:
                hooks[h.name] = inside
            at = defaultdict(set)
            for name, address in self.fixes():
                if h.address < address < end:
                    at[name].add(text(address))
            fixes.update({(h.name, name): sorted(v) for name, v in at.items()})
        return hooks, fixes

    def fixes(self):
        """[(installer, fix hook or launcher patch, address)]"""
        out = [(i.name, a) for i in self.installers for a in i.addresses]
        out += [(h.name, h.address) for h in self.table.hooks if FIX_HOOK.match(h.name)]
        patches = self.port / 'scripts/tlg_patches.py'
        if patches.exists():
            found = runpy.run_path(str(patches))
            out += [(name, address) for name, patch in found['PATCHES'].items() for address, *_ in patch]
            out += [(name, found[name]) for name in LAUNCHER_PATCHES if name in found]
        return out

    def behind_replaced(self):
        """{fix: 'call' and 'replace' hooks right before it}: the replaced functions it may be in."""
        calls = sorted((h for h in self.table.hooks if h.mode in hook_table.REPLACING), key=lambda h: h.address)
        out = defaultdict(set)
        for name, address in self.fixes():
            before = [h for h in calls if h.address <= address < h.address + NEAR]
            if before:
                out[name].add(before[-1].name)
        return {k: sorted(v) for k, v in sorted(out.items())}

    def in_replaced(self, game):
        """The same with the game's program: no other function starts between the replaced function's start and the fix, so it is inside."""
        calls = sorted((h for h in self.table.hooks if h.mode in hook_table.REPLACING), key=lambda h: h.address)
        out = defaultdict(set)
        for name, address in self.fixes():
            before = [h for h in calls if h.address < address < h.address + 0x20000]
            if before and not game.starts(before[-1].address + 1 - cppscan.IMAGE_BASE, address - cppscan.IMAGE_BASE):
                out[name].add(before[-1].name)
        return {k: sorted(v) for k, v in sorted(out.items())}

    def baseline(self):
        hooks, _ = self.in_left_out()
        return {'fixes': {i.name: sorted(text(a) for a in i.addresses) for i in self.installers}, 'hooks_left_out': hooks}


def reinit_lock(port=PORT):
    """([(call site, target, stub)], [restores]) of the re-init lock in probe.c."""
    s = cppscan.Source(Path(port) / 'src/probe.c')
    body = next(s.code[a:b] for name, a, b in s.functions if name == 'install_reinit_lock')
    calls = re.search(r'\bcalls\[\]\s*=\s*\{(.*?)\};', body, re.S).group(1)
    return ([(int(a, 16), int(b, 16), int(c)) for a, b, c in re.findall(r'\{(0x\w+),\s*(0x\w+),\s*(\d+)\}', calls)],
            [int(x, 16) for x in re.findall(r'0x\w+', re.search(r'\brestores\[2\]\s*=\s*\{([^}]*)\}', body).group(1))])


# A name made up from an address, by a decompiler or by hand. Our code says in our own words what the thing is.
MAP_NAME = re.compile('|'.join((
    '(?:FUN|DAT|LAB|PTR|UNK|SUB|sub)' + r'_[0-9a-f]{5}',
    # a jump label: L_ and the place inside the function
    r'\b(?:L|LAB|lab|loc|lbl)_[0-9a-f]{4,8}\b',
    # a word that ends in an address of the game's program (0x01000000 to 0x06ffffff, with or without the first 0). A word of hex digits only
    # (a hash, bytes) is no name, and a value behind 0x or a longer number is no address
    r'\b(?=\w*[g-zG-Z_])[A-Za-z_]\w*?(?<!0x)(?<![0-9])(?<![0-9a-f]{8})(?:0?[12](?:[0-9a-f]{6}|[0-9A-F]{6})|0[3-6](?:[0-9a-f]{6}|[0-9A-F]{6}))\b')))
OWN_TEXT = {'.c', '.cc', '.cpp', '.h', '.hpp', '.inc', '.comp', '.frag', '.vert', '.geom', '.glsl', '.py', '.sh', '.bat', '.ps1', '.lua', '.txt', '.md', '.json', '.tsv',
            '.cmake', '.yml'}
NOT_OURS = {'third_party', 'out', 'build', '__pycache__', 'node_modules', '.git'}


def map_names(port=PORT):
    """['file:line', ...] of the lines of the port with such a name."""
    found = []
    for folder, below, names in os.walk(port):
        below[:] = [d for d in below if d not in NOT_OURS]
        for name in names:
            path = Path(folder) / name
            if path.suffix in OWN_TEXT:
                lines = path.read_text(encoding='utf-8', errors='replace').split('\n')
                found += [f'{path.relative_to(port).as_posix()}:{i}' for i, line in enumerate(lines, 1) if MAP_NAME.search(line)]
    return found


class Game:
    """The game's own program (out/eboot.elf), addresses as in probe.c."""

    def __init__(self, path):
        self.data = Path(path).read_bytes()
        table, count = struct.unpack_from('<Q', self.data, 0x20)[0], struct.unpack_from('<H', self.data, 0x38)[0]
        self.loads = [struct.unpack_from('<IIQQQQ', self.data, table + i * 56) for i in range(count)]

    def read(self, address, size):
        for kind, _, offset, virtual, _, length in self.loads:
            if kind == 1 and virtual <= address and address + size <= virtual + length:
                return self.data[offset + address - virtual:offset + address - virtual + size]
        return b''

    def starts(self, start, end):
        """Function starts (push rbp; mov rbp, rsp after a return, jump or padding) in [start, end]."""
        return [start + m.start() + 1 for m in re.finditer(rb'[\xc3\xcc\x90\x00\xe9-\xeb\x0b\xff](?=\x55\x48\x89\xe5)', self.read(start, end - start + 4))]

    def callers(self, target, start=0, end=0x2000000):
        """Every address in [start, end) with a direct call (e8) of `target`."""
        out = []
        for kind, flags, offset, virtual, _, length in self.loads:
            if kind != 1 or not flags & 1:
                continue
            at = self.data.find(b'\xe8', offset)
            while 0 <= at < offset + length - 4:
                address = at - offset + virtual
                if start <= address < end and address + 5 + struct.unpack_from('<i', self.data, at + 1)[0] == target:
                    out.append(address)
                at = self.data.find(b'\xe8', at + 1)
        return out


def differences(now, committed):
    """One line of text for every fix and every hook that leaves others out that is not as committed."""
    return [f'{part} {k}: baseline {committed.get(part, {}).get(k)}, now {now[part].get(k)}'
            for part in now for k in {**now[part], **committed.get(part, {})} if now[part].get(k) != committed.get(part, {}).get(k)]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', default=PORT, help='another port folder')
    ap.add_argument('--write', action='store_true')
    args = ap.parse_args(argv)
    g = Guards(args.port)
    hooks, fixes = g.in_left_out()
    print(f'{len(g.left_out())} mid hooks leave game code out')
    for (hook, installer), at in fixes.items():
        print(f'  {hook} leaves out {installer}: {", ".join(at)}')
    for hook, names in hooks.items():
        print(f'  {hook} leaves out the hooks {", ".join(names)}')
    print('fixes right behind the start of a replaced function:')
    for name, before in g.behind_replaced().items():
        print(f'  {name}: {", ".join(before)}')
    program = g.port / 'out/eboot.elf'
    if program.exists():
        print("fixes inside a replaced function (read from the game's program):")
        for name, before in g.in_replaced(Game(program)).items():
            print(f'  {name}: {", ".join(before)}')
    if args.write:
        BASELINE.write_text(json.dumps(g.baseline(), indent=1) + '\n', encoding='utf-8', newline='\n')
        print(f'wrote {BASELINE}')
    wrong = differences(g.baseline(), json.loads(cppscan.read(BASELINE)))
    wrong += [f'{place}: a name made up from an address, say what the thing is' for place in map_names(g.port)]
    print(f'{len(wrong)} differences from the baseline and made-up names')
    print(''.join(f'{line}\n' for line in wrong), end='')
    return bool(wrong)


if __name__ == '__main__':
    sys.exit(main())
