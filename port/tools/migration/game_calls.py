"""List every call the renderer makes into the game's own code: which game function, how many arguments, from which file.

A game function gets its arguments in fixed registers. A call that passes too few compiles without a word and reads whatever is
left in the register: it crashed or not depending on the compile (commits 68f1cd3d7 and 6901bee45). So the counts are committed
(port/tests/data/arico_game_calls.tsv) and port/tests/test_game_call_args.py compares them.

    python port/tools/migration/game_calls.py            print what differs from the committed list (exit code 1 when something does, or a call is not understood)
    python port/tools/migration/game_calls.py --list     print the list
    python port/tools/migration/game_calls.py --sites    print every call site with its line
    python port/tools/migration/game_calls.py --write    write the committed list again, after a change made on purpose

How a target is written in the list:
    0x01c44560         a game function, by its address (also when the code calls "the original" of a hook on it)
    slot:0x30          a virtual call: the entry at that offset in the object's function table
    field:0x18         a function pointer read from the game's memory at that offset (also when written as offsetof(Record, field))
    other:<text>       anything else; the text is the expression as written

Arguments: "5" is five; "4+1f" is four in the ordinary registers and one float. CallA/CallG/CallOriginal take any arguments, so
for those only the total is known.
"""
import argparse
import json
import re
import sys
from collections import Counter, defaultdict, namedtuple
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import cppscan  # noqa: E402
import records  # noqa: E402

PORT = Path(__file__).resolve().parents[2]
BASELINE = PORT / 'tests/data/arico_game_calls.tsv'
HOOKS = 'arico/binding/data/CUSA03627.hooks.json'
HELPERS = r'\b(CallA|CallG|CallOriginal)\s*(?:<[^<>()]*>)?\s*\('
POINTER = re.compile(r'\(\s*PS4_SYSV_ABI\s*\*\s*\)\s*\(')
ALIAS = re.compile(r'\busing\s+(\w+)\s*=\s*([^;]*\(\s*PS4_SYSV_ABI\s*\*\s*\)\s*\([^;]*\))\s*;', re.S)
CAST = re.compile(r'\breinterpret_cast\s*<')

Call = namedtuple('Call', 'targets args file line function handed_on')


class Scan:
    def __init__(self, port):
        port = Path(port)
        self.sources = cppscan.load_renderer(port)
        self.records = records.Records(port)
        self.hooks = {}
        table = port / HOOKS
        if table.exists():
            self.hooks = {h['name']: int(h['game_address'], 16) for h in json.loads(table.read_text(encoding='utf-8'))['hooks']}
        self.shared = {}
        for s in self.sources:
            if s.name.endswith('.h'):
                self.shared.update(cppscan.constants(s))
        self.calls = []
        self._original = False  # the target being resolved is the original of a hook
        self.unclassified = []  # function pointer types of game functions this scanner does not understand
        for s in self.sources:
            s.address_constants = list(cppscan.CONSTANT.finditer(s.bare))
        self.shared_aliases = {}  # function pointer types a header names for every file that includes it
        for s in self.sources:
            if s.name.endswith('.h'):
                self.shared_aliases.update({m.group(1): self._pointer_types(s, m.group(2)) for m in ALIAS.finditer(s.bare)})
        for s in self.sources:
            self._file(s)

    # -- where a call goes ---------------------------------------------------------------------------------------------------------

    def _constant(self, src, name, pos):
        name = name.split('::')[-1]
        if re.fullmatch(r'0x[0-9a-fA-F]+(?:ull|u)?', name):
            return int(name.rstrip('ulUL'), 16)
        found = None
        for m in src.address_constants:
            if m.group(1) == name and (found is None or m.start() < pos):
                found = int(m.group(2), 16)
        return found if found is not None else self.shared.get(name)

    def _targets(self, src, expr, pos, depth=0):
        expr = self.records.resolve(' '.join(expr.split()))  # offsetof(Record, field) as its number
        m = re.fullmatch(r'(?:static_cast<u64>|u64|\w+::)*\(?\s*(?:\w+::)*(?:Global|InGame)\((.*)\)\)?', expr)
        if m:
            names = re.findall(r'(?:\w+::)*\w+', m.group(1))
            if '?' in m.group(1):  # Global(second ? A : B)
                names = re.findall(r'[?:]\s*((?:\w+::)*\w+)(?=\s*(?::(?!:)|$|\)))', m.group(1))
            elif len(names) != 1:
                names = []
            found = [self._constant(src, n, pos) for n in names]
            if found and None not in found:
                return [f'0x{a:08x}' for a in sorted(set(found))]
            inner = self._variable(src, m.group(1), pos, depth)
            if inner:
                return inner
            return [f'other:{expr}']
        m = re.fullmatch(r'[\w:]+(?:\([\w:]*\)|\.load\([\w:]*\))? \+ \(?(0x[0-9a-fA-F]+) - 0x1000000\)?', expr)
        if m:  # image start + address - link base
            return [f'0x{int(m.group(1), 16):08x}']
        m = re.fullmatch(r'[^?"]*\? (0x0[0-9a-fA-F]{7}|(?:\w+::)*At::\w+) : (0x0[0-9a-fA-F]{7}|(?:\w+::)*At::\w+)', expr)
        if m:
            return sorted(t if t.startswith('0x') else f'0x{self._constant(src, t, pos):08x}' for t in m.groups())
        m = re.fullmatch(r'\w+ != 0 \? (\w+) : ([^?:]+(?:::[^?:]+)*)', expr)
        if m:  # original != 0 ? original : the address itself
            return sorted({t for part in m.groups() for t in self._targets(src, part, pos, depth + 1)})
        m = re.search(r'(?:OriginalEntry|NativeMemory::Entry)\((.*)\)', expr)
        if m:
            names = re.findall(r'"(\w+)"', expr)
            if names:
                return [self.hook_target(n) for n in names]
            here = src.function_at(pos)
            given = self._parameter(src, m.group(1), here, depth) if here and re.fullmatch(r'\w+', m.group(1)) else None
            return given or [f'other:{expr}']
        m = re.search(r'\b(?:Vcall|Virtual|Slot|TableSlot)\((.*?)\)(?: - (?:\w+::)*ImageBase\(\) \+ 0x1000000)?$', expr)
        if m:
            return [f'slot:{cppscan.split_list(m.group(1))[-1]}']
        m = re.fullmatch(r'(?:\w+::)*Rd?<u64>\((.*)\)', expr)
        if m:
            offset = re.search(r'(?:\+|,)\s*(0x[0-9a-fA-F]+|\d+)\s*$', m.group(1))
            table = re.match(r'(?:\w+::)*Rd?<u64>\(', m.group(1))
            return [f'{"slot" if table else "field"}:{hex(int(offset.group(1), 0)) if offset else "0x0"}']
        return self._variable(src, expr, pos, depth) or [f'other:{expr}']

    def hook_target(self, name):
        self._original = True
        return f'0x{self.hooks[name]:08x}' if name in self.hooks else f'other:entry {name}'

    def _variable(self, src, expr, pos, depth):
        """A local variable: follow its last assignment before the call, in the same function."""
        m = re.fullmatch(r'(\w+)(?:\.load\([^()]*(?:\([^()]*\))?[^()]*\))?', expr.strip())
        here = src.function_at(pos)
        if not m or not here or depth > 4:
            return None
        name, best = m.group(1), None
        for a in re.finditer(r'\b' + name + r'(?:\s*=(?!=)|\{(?!0?\}))\s*', src.bare[here[1]:pos]):
            best = here[1] + a.end()
        for a in re.finditer(r'\b(\w+)\(\s*"[^"]*"[^;{}]*\[&?\]\s*\(\s*u64\s+' + name + r'\s*\)', src.bare[here[1]:pos]):
            at = here[1] + a.start()  # SlotRingRun("Hook", ..., [&](u64 original) {...}): the helper hands over the hook's original
            if best is None or at > best:
                return [self.hook_target(re.search(r'"(\w+)"', src.code[at:]).group(1))]
        if best is None:
            return self._parameter(src, name, here, depth) or [f'other:{name} given to {here[0]}']
        end = best
        while end < len(src.bare) and src.bare[end] not in ';,}':
            end = cppscan.matching(src.bare, end) + 1 if src.bare[end] in '({[' else end + 1
        value = src.code[best:end].strip()
        if value == f'{name}':
            return None
        return self._targets(src, value, best, depth + 1)

    def _parameter(self, src, name, here, depth):
        """The target is a parameter of a small helper (Call1(address, object)): take it from every call of that helper."""
        function, body, _ = here
        heads = list(re.finditer(r'\b' + re.escape(function) + r'\s*\(', src.bare[:body]))
        if not heads:
            return None
        params = cppscan.split_list(src.bare[heads[-1].end():cppscan.matching(src.bare, heads[-1].end() - 1)])
        index = [i for i, p in enumerate(params) if re.search(r'\b' + name + r'$', p.split('=')[0].strip())]
        if not index:
            return None
        found = []
        default = re.fullmatch(r'[^=]*=\s*((?:\w+::)*At::\w+)\s*', params[index[0]])
        if default:  # the address used by callers that leave the argument out
            found.append(f'0x{self._constant(src, default.group(1), body):08x}')
        local = [src] if 'original' not in name else self.sources
        for s in local:
            for m in re.finditer(r'\b' + re.escape(function) + r'\s*(?:<[^<>;(){}]*>)?\(', s.bare):
                if s is src and m.start() == heads[-1].start() or not s.function_at(m.start()):
                    continue
                args = cppscan.split_list(s.code[m.end():cppscan.matching(s.bare, m.end() - 1)])
                if len(args) > index[0]:
                    text = args[index[0]]
                    if text.startswith('"'):
                        found.append(self.hook_target(text.strip('"')))
                        continue
                    known = self._constant(s, text, m.start()) if re.fullmatch(r'[\w:]+', text) else None
                    found += [f'0x{known:08x}'] if known else self._targets(s, text, m.start(), depth + 1)
        return sorted(set(found)) or None

    # -- how many arguments --------------------------------------------------------------------------------------------------------

    @staticmethod
    def signature(types):
        parts = [t for t in cppscan.split_list(types) if t not in ('void', '...')]
        floats = sum(bool(re.match(r'(?:const\s+)?(?:float|double|__m128\w*|f32)\b(?!\s*\*)', t)) for t in parts)
        return f'{len(parts) - floats}+{floats}f' if floats else str(len(parts))

    def _pointer_types(self, src, text):
        m = POINTER.search(text)
        end = cppscan.matching(text, m.end() - 1)
        return text[m.end():end]

    def _file(self, src):
        aliases = [(m.start(), m.group(1), self._pointer_types(src, m.group(2)), m.end()) for m in ALIAS.finditer(src.bare)]
        understood = [(a[0], a[3]) for a in aliases]
        for m in CAST.finditer(src.bare):
            close = cppscan.matching(src.bare, m.end() - 1)
            kind = src.bare[m.end():close].strip()
            if POINTER.search(kind):
                types = self._pointer_types(src, kind)
                understood.append((m.start(), close))
            else:
                known = [a for a in aliases if a[1] == kind.split('::')[-1]]
                shared = self.shared_aliases.get(kind.split('::')[-1])
                if not known and shared is None:
                    continue
                before = [a for a in known if a[0] < m.start()]
                types = (before or known)[-1][2] if known else shared
            if 'A...' in types:
                continue  # the body of CallA/CallG/CallOriginal
            open_ = src.bare.index('(', close)
            expr = src.code[open_ + 1:cppscan.matching(src.bare, open_)]
            if expr.strip().startswith('&') or 'FindHandler(' in expr:
                continue  # one of our own functions
            args = self.signature(types)
            self._add(src, m.start(), self._targets(src, expr, m.start()), args)
        for m in re.finditer(HELPERS, src.bare):
            if re.search(r'\bu64\s+$', src.bare[:m.start()]):
                continue  # the definition
            parts = cppscan.split_list(src.code[m.end():cppscan.matching(src.bare, m.end() - 1)])
            if m.group(1) == 'CallOriginal':
                names = re.findall(r'"(\w+)"', parts[0])
                targets = [self.hook_target(n) for n in names] or [f'other:{parts[0]}']
            else:
                targets = self._targets(src, f'Global({parts[0]})', m.start())
            self._add(src, m.start(), targets, str(len(parts) - 1))
        for m in POINTER.finditer(src.bare):
            if not any(a <= m.start() <= b for a, b in understood):
                self.unclassified.append(f'{src.name}:{src.line(m.start())}')

    def _add(self, src, pos, targets, args):
        here = src.function_at(pos)
        handed_on = self._original and ordinary(args) >= 6
        self._original = False
        self.calls.append(Call(tuple(targets), args, src.name, src.line(pos), here[0] if here else '', handed_on))

    # -- results -------------------------------------------------------------------------------------------------------------------

    def rows(self):
        """{(target, args, file): number of call sites}"""
        out = Counter()
        for c in self.calls:
            for t in c.targets:
                out[t, c.args, c.file] += 1
        return out

    def by_address(self, handed_on=False):
        """{address: {arguments: [call sites]}}; a hook that hands its call on to the original with all six ordinary registers (it does
        not know how many the function reads, so more is harmless) counts apart."""
        out = defaultdict(lambda: defaultdict(list))
        for c in self.calls:
            for t in c.targets:
                if t.startswith('0x') and c.handed_on == handed_on:
                    out[t][c.args].append(f'{c.file}:{c.line} ({c.function})')
        return {t: dict(v) for t, v in sorted(out.items())}

    def different_counts(self):
        """The functions called with more than one argument count."""
        return {t: sites for t, sites in self.by_address().items() if len({total(a) for a in sites}) > 1}

    def lost_by_handing_on(self):
        """{address: {arguments: [call sites]}} of the hooks that hand on less than another call of the same function passes: a float
        (they travel in registers of their own) or an argument after the sixth (it lies on the stack)."""
        out = {}
        plain = self.by_address()
        for t, sites in self.by_address(handed_on=True).items():
            known = [*plain.get(t, ()), *sites]
            lost = {a: s for a, s in sites.items() if any(floats(k) > floats(a) or ordinary(k) > max(6, ordinary(a)) for k in known)}
            if lost:
                out[t] = lost
        return out


def ordinary(args):
    return int(args.split('+')[0])


def floats(args):
    return int(args.split('+')[1].rstrip('f')) if '+' in args else 0


def total(args):
    return ordinary(args) + floats(args)


HEADER = '# Calls into the game\'s code: target, arguments, call sites, file. Written by port/tools/migration/game_calls.py --write\n'


def as_text(rows):
    return HEADER + ''.join(f'{t}\t{a}\t{n}\t{f}\n' for (t, a, f), n in sorted(rows.items()))


def from_text(text):
    rows = Counter()
    for line in text.splitlines():
        if line and not line.startswith('#'):
            t, a, n, f = line.split('\t')
            rows[t, a, f] += int(n)
    return rows


def differences(now, committed):
    """One line of text for every (target, arguments, file) with another number of call sites than committed."""
    return [f'{t} with {a} arguments in {f}: baseline {committed.get((t, a, f), 0)} call sites, now {now.get((t, a, f), 0)}'
            for t, a, f in sorted({*now, *committed}) if now.get((t, a, f), 0) != committed.get((t, a, f), 0)]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--port', default=PORT, help='another port folder')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--sites', action='store_true')
    ap.add_argument('--write', action='store_true')
    a = ap.parse_args(argv)
    scan = Scan(a.port)
    if a.write:
        BASELINE.parent.mkdir(exist_ok=True)
        BASELINE.write_text(as_text(scan.rows()), encoding='utf-8', newline='\n')
    elif a.sites:
        for c in sorted(scan.calls):
            print(f'{" ".join(c.targets)}\t{c.args}\t{c.file}:{c.line}\t{c.function}')
    elif a.list:
        print(as_text(scan.rows()), end='')
    wrong = differences(scan.rows(), from_text(BASELINE.read_text(encoding='utf-8')))
    print(''.join(f'{line}\n' for line in wrong), end='', file=sys.stderr)
    addresses = {t for c in scan.calls for t in c.targets if t.startswith('0x')}
    other = sum(t.startswith('other:') for c in scan.calls for t in c.targets)
    print(f'{len(scan.calls)} call sites, {len(addresses)} game functions, {other} targets not resolved, '
          f'{len(scan.different_counts())} functions called with different counts, {len(scan.lost_by_handing_on())} handed on '
          f'with an argument lost, {len(wrong)} differences from the committed list, not understood: {scan.unclassified}', file=sys.stderr)
    return bool(wrong or scan.unclassified)


if __name__ == '__main__':
    sys.exit(main())
