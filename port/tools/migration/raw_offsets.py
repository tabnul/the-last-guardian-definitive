"""Raw offsets into game records: a plain number that says where in the game's memory something lies.

The named form is the rule: `R<u32>(rd + offsetof(RenderDevice, swap_chain))`, never `R<u32>(rd + 0x2d0)`
(docs/agents/hooking-a-game-function.md, "Naming a field").
raw_offsets.txt holds what each file still had when the check was made; a file may have fewer, never more. After taking some out:
raw_offsets.py --lower writes the smaller numbers. It never raises one. `--list` shows every place.

The check looks at what a number means, not at how the line is written. It counts a plain number that is
- added to or taken from a game address: inside a read or write, in a copy, in an argument, in `u64 row = table + 0x40`, on a register
  (`c->rbp - 0x40`), after a field (`x + offsetof(Node, matrix) + 8`), on a byte pointer into game memory, and as an index of one;
- given to a function that adds it to a game address: Rd/Wr(base, number), Vcall(object, number) and helpers a file makes itself,
  such as `auto at = [&](u64 o) { return R<float>(rec + o); };` and then at(0x3a0);
- added in the argument of a function that reads through it (IsHeapPointer(ctx + 0x88)) or of a call into the game (CallA(f, row + 0x10));
- in a list, a table, a variable or a loop whose values are added to a game address: `for (u32 at : {0x90, 0x98}) W<u64>(rd + at, 0)`;
- the size of a game record: from one row to the next (`rows + 0x60 * i`, `rows + (i << 7)`), copied, cleared or compared with a game
  address on one side (`memcpy(own, record, 0x60)`), asked from the game's memory functions (`CallA(At::OperatorNew, u64{0x98})`), or given
  to a function that takes a game address and then `bytes`, `size`, `stride`, `each` or `elem...` (`Zero(record, 0x278)`);
- the number of a field in `ItemAt<type>(record, number)`: from 4 on, for a float from 16 on (a matrix has elements 0 to 15).
A name is a game address when the same function reads or writes through it (or takes a field of it), or gets it by such a sum.
A prefix makes no difference: G::Vcall is Vcall.

How a harmless number is told apart: it never reaches a game address (shader numbers, vertex counts, hash numbers, growth limits,
lengths of texts, our own buffers, files and dumps), it is rounding or a mask (`(x + 0xf) & ~0xf`), it steps by one word or less
(`i * 8`) or along a typed pointer (`rows + 4`), it counts a `sizeof`, or it is the size of a vector, a matrix or two matrices (0x10, 0x40, 0x80).
Comments are not read. Hard-coded game addresses are for boundaries.py.

What the check cannot see: a record whose size is 0x10, 0x40 or 0x80; offsets into our own copy of a record; the size of a plain
buffer of ours that stands for a record (`u8 message[0x50]`) when it is handed to the game and not copied; an offset or a size that is
a position in a ring first and is added to the address later (`next = used + 0x30`); numbers behind a second name in one declaration
(`u64 a = x, b = 0x48;`), in `emplace_back` or behind a typed member pointer; the second word given to `Job`.
"""
import argparse
import re
import sys
from functools import cache
from pathlib import Path

import cppscan

PORT = Path(__file__).resolve().parents[2]
ALLOWED = Path(__file__).with_name('raw_offsets.txt')
HEADER = '# Raw record offsets each file of the renderer may still have; see raw_offsets.py. The numbers only go down.\n'
NUM = r"(?:0[xX][0-9a-fA-F']+|\d[\d']*)[uUlL]*"
NUMBER = re.compile(NUM)
IN_SUM = re.compile(rf"(?<=[-+] ){NUM}(?![\w.'])|(?<![\w.']){NUM}(?= [-+] )")
TEMPLATE = r'<((?:[^<>();]|<[^<>();]*>)*)>\s*\('
ACCESS = re.compile(r'\b(R|W|Rd|Wr|Read|Write|ItemAt|reinterpret_cast)' + TEMPLATE)
USE = re.compile(r'\b(?:std::)?(memcpy|memset|memmove|Copy16|Copy64|Vcall|offsetof)\s*\(|\.(Put)(?:<\w+>)?\s*\(')
NAME = re.compile(r'(?:\w+(?:\.|->))*[A-Za-z_]\w*')
REGISTER = re.compile(r'(?:\w+(?:->|\.))+r(?:[a-d]x|[sd]i|[bs]p|\d+)')
GIVES_ADDRESS = re.compile(r'(?:\w+::)*(?:R<u64>|Read<u64>|Rd<u64>|GuestTcb|Global|Vcall|TableSlot|reinterpret_cast<u64>)\s*\(')
POINTER = re.compile(r'\b(\w+)\s*\*+\s*(?:const\s+)?(\w+)\b\s*(?:=\s*([^;]*))?')
VALUE = re.compile(r'\b(?:u64|auto)\s+(\w+)\s*=\s*((?:[^;{]|(?<=\w)\{)*);')
HELPER = re.compile(r'\b(?:auto|u64|u32|u16|u8|s32|float|void|bool|T)\s+(\w+)\s*(?:=\s*\[[^\]]*\]\s*(?:<[^<>]*>\s*)?)?\(([^(){};]*)\)[^{};()]*\{')
CALL = re.compile(r'\b(\w+)(?:<\w+>)?\(')
ARRAY = re.compile(r'\b[A-Za-z_]\w*(?:<[^<>;()]*>)?\s+(\w+)\[[^\]]*\](?:\[[^\]]*\])*\s*(?:[;={,)])')
COUNTER = re.compile(rf'\b(?:u64|u32|s32|int|size_t|auto) (\w+) = {NUM};|\b(\w+) \+= {NUM}\)')
CHOICE = re.compile(rf'\? {NUM} : |: {NUM}$')
SIZE = re.compile(r'\w*(?:size|bytes|count|length|step\w*|elem|index|column|pos)|n|i|k')
PLACE = re.compile(r'offset|off|\w+_slot')
LIST_CALL = re.compile(r'\b(\w+)\(\{([^{}]*)\}\)')
ALLOCATES = re.compile(r'\b(?:\w*Alloc\w*|ThreadBlock)\s*\(|\bCallA\((?=At::\w*(?:Alloc|Malloc|OperatorNew|NewArray)\w*,)')
TAKES_SIZE = re.compile(r'(?:\bauto (\w+) = \[[^\]]*\]|\b(?:u64|u32|void|bool|T) (\w+))\((u(?:64|32) [^()]*)\)')
SIZE_WORD = re.compile(r'\b(?:u32|u64|size_t) (?:bytes|size|elem\w*|stride|each)(?: = .*)?')
NEW_OBJECT = re.compile(r'\bCallA\(At::\w*(?:OperatorNew|Malloc|NewArray)\w*, |\bGlobal\((?:\w+::)*At::\w*OperatorNew\w*\)\)\(|, allocate\)\)\)\(\w+, ')
VECTORS = {0x10, 0x40, 0x80}  # a vector, a matrix, two matrices: copied everywhere and no size of a game record
BYTES = {'u8', 'byte', 'char', 'uint8_t'}


def arguments(code, opening):
    return cppscan.split_list(code[opening + 1:cppscan.matching(code, opening)])


def edges(code, place):
    """Where the expression around code[place] begins and ends: at the bracket, comma or operator around it that is no + - *"""
    depth, start = 0, place - 1
    while start >= 0:
        c = code[start]
        if c in ')]}':
            depth += 1
        elif c in '([{':
            if depth == 0:
                break
            depth -= 1
        elif depth == 0 and c == '>' and code[start - 1] == '-':
            start -= 1
        elif depth == 0 and c == '>' and code[start + 1] == '(':  # Name<type>(...)
            open_angles = 1
            while open_angles and start > 0:
                start -= 1
                open_angles += (code[start] == '>') - (code[start] == '<')
        elif depth == 0 and c == ':' and code[start - 1] == ':':
            start -= 1
        elif depth == 0 and (c in ',;?=&|!:<>' or code[start - 5:start + 1] == 'return'):
            break
        start -= 1
    depth, end = 0, place
    while end < len(code):
        c = code[end]
        if c in '([{':
            depth += 1
        elif c in ')]}':
            if depth == 0:
                break
            depth -= 1
        elif depth == 0 and c == '-' and code[end + 1:end + 2] == '>':
            end += 1
        elif depth == 0 and c == ':' and code[end + 1:end + 2] == ':':
            end += 1
        elif depth == 0 and c == '<' and (m := re.match(TEMPLATE, code[end:end + 200])):
            end += m.end() - 2
        elif depth == 0 and c in ',;?=&|!:<>':
            break
        end += 1
    return start + 1, end


def terms(expression):
    """[(place, term)] of a sum, without casts and outer brackets"""
    out, depth, start = [], 0, 0
    for i, c in enumerate(expression + ' + '):
        depth += (c in '([{') - (c in ')]}')
        if depth == 0 and c in '+-' and (expression + ' + ')[i - 1:i + 2] == f' {c} ':
            out.append((start, bare(expression[start:i])))
            start = i + 1
    return out


def bare(term):
    term = re.sub(r'^static_cast<(?!u8|u16|u32|s32|int)[^()]*>(?=\()', '', term.strip())  # a narrow one is no address
    while term.startswith('(') and cppscan.matching(term, 0) == len(term) - 1:
        term = term[1:-1].strip()
    return term


def names(expression):
    return {t for _, t in terms(expression) if NAME.fullmatch(t)}


def is_number(term):
    """A plain number, or a choice with one in it: `(wide ? 0x58 : 0x54)`"""
    if NUMBER.fullmatch(term):
        return True
    outer = re.sub(r'\([^()]*\)', '', re.sub(r'\([^()]*\)', '', re.sub(r'\([^()]*\)', '', term)))
    return '?' in outer and any(re.search('[1-9]', m[0]) for m in CHOICE.finditer(outer))


def steps_on(before, number):
    """`list + 8 * i + 8`: the element after this one"""
    return any(re.match(rf'{number}[uUlL]* \* ', t) for _, t in terms(before))


def number(term):
    return int(re.sub("[uUlL']", '', term), 0)


def record_size(term):
    """The size in `0x60 * i`, `i * 0x60` or `i << 6`: that of a record when it is more than one word. `sizeof(Row) * 24` is a count"""
    if 'sizeof(' not in term and (m := re.search(rf'^({NUM}) \* |(?: \* |(<<) )({NUM})$', bare(term))):
        size = 1 << number(m[3]) if m[2] else number(m[1] or m[3])
        return size if 8 < size < cppscan.IMAGE_BASE else 0
    return 0


def is_address(term, known):
    if term in known or REGISTER.fullmatch(term) or re.fullmatch(r'(?:\w+::)*At::\w+', term):
        return True
    m = GIVES_ADDRESS.match(term)
    if m and cppscan.matching(term, m.end() - 1) == len(term) - 1:
        return True
    parts = terms(term)
    return len(parts) > 1 and any(is_address(t, known) for _, t in parts)


def addresses(code):
    """(names of game addresses, names of byte pointers into game memory) of one function"""
    typed, from_game = set(ARRAY.findall(code)), {}
    for m in POINTER.finditer(code):
        typed.add(m[2])
        cast = m[3] and re.match(r'reinterpret_cast' + TEMPLATE, m[3])
        if cast and (m[1] in BYTES or m[1] == 'auto' and set(re.findall(r'\w+', cast[1])) & BYTES):
            from_game[m[2]] = m[3][cast.end():cppscan.matching(m[3], cast.end() - 1)]
    known = set()
    for m in ACCESS.finditer(code):
        if m[1] != 'reinterpret_cast' or m[2].strip().endswith('*'):
            known |= {n for a in arguments(code, m.end() - 1)[:1] for n in names(a)}
    for m in USE.finditer(code):
        if m[1] == 'offsetof':
            start, end = edges(code, m.start())
            known |= names(code[start:end])
        else:
            known |= {n for a in arguments(code, m.end() - 1)[:2 if m[1] and m[1] != 'Vcall' else 1] for n in names(a)}
    known -= typed | {n for n in {a or b for a, b in COUNTER.findall(code)} if not re.search(rf'(?<![\w.] ){n} = {GIVES_ADDRESS.pattern}', code)}
    before = -1
    while before != len(known):
        before = len(known)
        for m in VALUE.finditer(code):
            if len(parts := terms(m[2])) > 1 and any(is_address(t, known) for _, t in parts):
                known.add(m[1])
            elif len(parts) == 2 and m[1] in known and (NUMBER.fullmatch(parts[1][1]) or record_size(parts[1][1])):
                known |= names(m[2]) - typed
    bytes_of = {name for name, at in from_game.items() if any(is_address(t, known) for _, t in terms(at))}
    return known | bytes_of, bytes_of, typed - bytes_of


def makers(code):
    """Functions that only give back their base plus or minus their parameter, and whose answer is read or written through"""
    for m in HELPER.finditer(code):
        body = code[m.end():cppscan.matching(code, m.end() - 1)]
        name = re.search(r'\w+$', m[2])
        if name and ',' not in m[2] and re.fullmatch(rf'\s*return [^;]*(?:[-+] \(?{name[0]}\b|\b{name[0]}\)? [-+] )[^;]*;\s*', body):
            if re.search(rf'\b(?:R|W)<[^<>]*>\({m[1]}\(|reinterpret_cast<[^<>]*\*>\({m[1]}\(', code):
                yield m[1]


def readers(code):
    """{name: which arguments} of the functions in this code that read or write through a parameter as it is"""
    out = {}
    for m in HELPER.finditer(code):
        body = code[m.end():cppscan.matching(code, m.end() - 1)]
        known = addresses(body)[0]
        for i, parameter in enumerate(m[2].split(',')):
            words = re.findall(r'\w+', parameter.split('=')[0])
            if len(words) == 2 and words[0] == 'u64' and words[1] in known:
                out[m[1]] = out.get(m[1], frozenset()) | {i}
    return out


def definitions(code, others=()):
    """[(place, name, which arguments)] of the functions in this code: the arguments that are added to a game address or handed to one of `others`"""
    found, passed_on = [], dict(others)
    for m in HELPER.finditer(code):
        which = set()
        body = code[m.end():cppscan.matching(code, m.end() - 1)]
        known = addresses(body)[0]
        for i, parameter in enumerate(m[2].split(',')):
            words = re.findall(r'\w+', parameter.split('=')[0])
            if len(words) < 2 or '*' in parameter or 'float' in words or ',' in m[2] and SIZE.fullmatch(words[-1]):
                continue
            if PLACE.fullmatch(words[-1]) and re.search(rf'(?:Step::\w+, (?:\w+, )*|memcpy\([^;]*\(){words[-1]}\b', body):
                which |= {i}
            if re.search(rf'\.data\(\) \+ \({words[-1]} - {NUM}\)', body):  # a copy of a part of a game record
                which |= {i}
            for use in re.finditer(rf'(?:[-+] |\()({words[-1]})\b(?= [-+] |[,;)\]])', body):
                rest = [t for _, t in terms(body[slice(*edges(body, use.start(1)))]) if t != words[-1] and not re.match('offsetof|sizeof|-', t)]
                if rest and words[-1] in known or any(is_address(t, known) for t in rest):
                    which |= {i}
            for call in CALL.finditer(body):
                args = arguments(body, call.end() - 1) if call[1] in passed_on else []
                if any(place < len(args) and args[place] == words[-1] for place in passed_on.get(call[1], ())):
                    which |= {i}
        found.append((m.start(), m[1], frozenset(which)))
    return found


def helpers(code, others=()):
    """{name: which arguments}, for functions that are known in every file"""
    out, before = {}, None
    while out != before:  # a helper can hand its argument on to one that hands it on
        before = dict(out)
        for _, name, which in definitions(code, dict(others) | before):
            if which:
                out[name] = out.get(name, frozenset()) | which
    return out


@cache
def shared_helpers():
    code = '\n'.join(cppscan.without_comments(cppscan.read(p), strings=False) for p in sorted((PORT / 'arico/binding').glob('*.h')))
    return helpers(code)


def in_region(code):
    known, bytes_of, ours = addresses(code)
    read_through = {m.end() for m in ACCESS.finditer(code) if m[1] != 'reinterpret_cast' or m[2].strip().endswith('*')}
    for m in IN_SUM.finditer(code):
        if re.match(r'\s*(?:[*/%]|<<)', code[m.end():m.end() + 9]) or re.search(r'[*/%]\s*$', code[:m.start()]):
            continue
        value = int(re.sub("[uUlL']", '', m[0]), 0)
        if value <= 1 or value >= cppscan.IMAGE_BASE:
            continue
        start, end = edges(code, m.start())
        if re.search(r'(?:^|[^\w>])\($', code[:start]) and re.match(r'\)\s*(?:>>|& ~|/|%)', code[end:end + 9]):
            continue
        others = [t for _, t in terms(code[start:end]) if not NUMBER.fullmatch(t)]
        if any('.data()' in t for t in others) or steps_on(code[start:m.start()], m[0]):
            continue
        if any(is_address(t, known) for t in others) or start in read_through and not any(
                t in ours or t.startswith('&') or t.endswith('.size()') for t in others):
            yield m.start(), ' '.join(code[start:end].split())
    for m in re.finditer(r'[-+] (?=\()', code):
        if '?' in (inner := code[m.end() + 1:cppscan.matching(code, m.end())]) and is_number(inner):
            start, end = edges(code, m.start())
            if any(is_address(t, known) for _, t in terms(code[start:end])):
                yield m.start(), ' '.join(code[start:end].split())
    for m in re.finditer(rf'\b(\w+)\[({NUM})\]', code):
        if m[1] in bytes_of and re.search('[1-9]', m[2]):
            yield m.start(), m[0]


def sums(code):
    """[(place, text)] of every sum"""
    return sorted({(start, code[start:end]) for start, end in {edges(code, m.start() + 1) for m in re.finditer(' [-+] ', code)}})


def listed(name, code, whole):
    """[(place in `whole`, number)] that an offset name such as `field`, `row.source` or `Starts[i]` can stand for, from the list it walks through"""
    first, _, column = name.partition('.')
    place = 0
    if m := re.search(rf'\bfor \([^;(){{}}]*?(?:\b{first}|\[([^\]]*\b{first}\b[^\]]*)\]) : (\{{|\w+\))', code):
        if m[1]:
            place, column = [x.strip() for x in m[1].split(',')].index(first), first
        source = m[2]
        if source == '{':
            yield from ((None, m.start(2) + i, n) for i, n in enumerate(rows(code, m.end() - 1, column, place, whole)))
            return
        first = source[:-1]
    elif not re.search(rf'\b{first}\[', code):
        return
    for m in re.finditer(rf'\b(\w+)(?:<[^;=]*>)? {first}(?:\[[^\]]*\])* ?(?:= ?)?\{{', whole):
        yield from (('file', m.start() + i, n) for i, n in enumerate(rows(whole, m.end() - 1, column, place, whole, m[1])))


def rows(code, opening, column, place, whole, kind=''):
    inside = arguments(code, opening)
    if len(inside) == 1 and inside[0].startswith('{') and inside[0].count('{') > 1:  # std::array{{...}}
        inside = arguments(inside[0], 0)
    if column and (m := re.search(rf'\bstruct {kind} \{{([^{{}}]*)\}}', whole)) if kind else None:
        fields = [f for line in m[1].split(';') for f in re.findall(r'(\w+)(?:\s*=[^,]*)?(?:,|$)', line.strip())]
        place = fields.index(column) if column in fields else place
    for row in inside:
        row = re.sub(r'^[A-Za-z_][\w:<>, ]*(?=\{)', '', row)  # std::pair{4, 0x90}
        if row.startswith('{'):
            cells = arguments(row, 0)
            row = next((c.split('=')[1].strip() for c in cells if c.startswith(f'.{column} =')), cells[place] if place < len(cells) else '')
        if NUMBER.fullmatch(row) and number(row) > 1:
            yield row


def in_lists_and_sizes(code, whole):
    """The numbers that reach a game address by a detour: record sizes, offsets kept in a variable or a list, loop ends, and sizes of copies"""
    known, bytes_of, _ = addresses(code)
    offsets = {}
    for start, text in sums(code):
        parts = terms(text)
        if any('.data()' in t for _, t in parts) or not any(is_address(t, known) for _, t in parts):
            continue
        for at, term in parts:
            if record_size(term) and not is_address(term, known):
                yield start + at, text
            elif len(parts) > 1 and (NAME.fullmatch(term) and not REGISTER.fullmatch(term) or re.fullmatch(r'\w+\[[^\]]*\](?:\.\w+)?', term)):
                offsets[re.sub(r'\[[^\]]*\]', '', term)] = text
    for m in re.finditer(r'\b(?:Rd|Wr|Read|Write)' + TEMPLATE, code):
        if len(args := arguments(code, m.end() - 1)) > 1 and NAME.fullmatch(args[1]):
            offsets[args[1]] = args[1]
    for name in offsets:
        for m in re.finditer(rf'\b(?:u64|u32|s64|s32|int|auto) {re.escape(name)} = ((?:[^;{{]|(?<=\w){{)*);', code):
            loop = re.search(r'\bfor \((?:const )?$', code[:m.start()])
            for _, term in terms(m[1]):
                if record_size(term) or len(terms(m[1])) == 1 and is_number(term) and term not in ('0', '1'):
                    yield m.start(1), m[0]
            if loop and (end := re.match(rf'\s*[^;]*\b{name} (?:!=|<|<=) ({NUM});', code[m.end():])) and number(end[1]) > 8:
                yield m.end() + end.start(1), m[0] + end[0]
        for where, place, n in listed(name, code, whole):
            yield (~place if where else place), f'{name}: {n}'
    for m in re.finditer(r'\b(?:std::)?(?:memcpy|memmove|memset|memcmp)\s*\(', code):
        args = arguments(code, m.end() - 1)
        if len(args) != 3 or not any(into_game(a, known, bytes_of) for a in args[:2]):
            continue
        for _, term in terms(args[2]):
            own = re.fullmatch(r'sizeof\((\w+)(?:\[\w+\])?\)', term)
            own = own and re.search(rf'\bu8 {own[1]}(?:\[\w+\])?\[({NUM})\][; ]', code)
            size = number(own[1]) if own else number(term) if NUMBER.fullmatch(term) else record_size(term)
            if size > 8 and (size not in VECTORS or record_size(term)):
                yield m.start(), m[0] + ', '.join(args) + ')'
    for m in re.finditer(ALLOCATES, code):
        for a in arguments(code, code.index('(', m.start())):
            parts = [t for _, t in terms(re.sub(r'^\w+\{(.*)\}$', r'\1', a))]
            if any(record_size(t) or len(parts) > 1 and NUMBER.fullmatch(t) and number(t) > 8 for t in parts):
                yield m.start(), m[0] + a
    for m in re.finditer(r'\bItemAt<([^<>]*)>\s*\(', code):
        args = arguments(code, m.end() - 1)
        if len(args) == 2 and NUMBER.fullmatch(args[1]) and number(args[1]) >= (16 if m[1] == 'float' else 4):
            yield m.start(), m[0] + ', '.join(args) + ')'


def size_takers(code):
    """{name: which arguments} of the functions in this code with a game address first and a size of something there"""
    out = {}
    for m in TAKES_SIZE.finditer(code):
        if which := {i for i, p in enumerate(cppscan.split_list(m[3])) if SIZE_WORD.fullmatch(p.strip())}:
            out[m[1] or m[2]] = which
    return out


@cache
def shared_size_takers():
    headers = (p for name, p in cppscan.renderer_files(PORT) if p.suffix == '.h')
    return size_takers('\n'.join(cppscan.without_comments(cppscan.read(p), strings=False) for p in headers))


def lone_sizes(code):
    """[(place, text)] of a size that stands alone as an argument: `CallA(At::OperatorNew, u64{0x98})`, `Zero(record, 0x278)`"""
    takers = shared_size_takers() | size_takers(code)
    given = [(m.start(), m.end() - 1, takers[m[1]]) for m in CALL.finditer(code) if m[1] in takers]
    for start, opening, which in given:
        args = arguments(code, opening)
        yield from ((start, code[start:opening + 1] + ', '.join(args) + ')', args[i]) for i in which if i < len(args))
    for m in NEW_OBJECT.finditer(code):
        size = re.match(r'[^(),;]*', code[m.end():])[0]
        yield m.start(), m[0] + size, size


def into_game(argument, known, bytes_of):
    for m in re.finditer('reinterpret_cast' + TEMPLATE, argument):
        if any(is_address(t, known) for _, t in terms(argument[m.end():cppscan.matching(argument, m.end() - 1)])):
            return True
    return any(t in bytes_of for _, t in terms(argument))


def places(text):
    """[(position, code)] of every raw offset"""
    code = cppscan.without_comments(text, strings=False)
    regions, last = [], 0
    finder = cppscan.Source.__new__(cppscan.Source)
    finder.bare, finder._functions = code, None
    for _, start, end in finder.functions:
        head = max(code.rfind(c, 0, start) for c in ';}') + 1
        regions += [(last, max(last, head)), (max(last, head), end)]
        last = end
    regions.append((last, len(code)))
    found = {start + place: what for start, end in regions for place, what in in_region(code[start:end])}
    for start, end in regions:
        for place, what in in_lists_and_sizes(code[start:end], code):
            found[~place if place < 0 else start + place] = ' '.join(what.split())
    for m in ACCESS.finditer(code):
        if m[1] in ('Rd', 'Wr', 'Read', 'Write') and len(args := arguments(code, m.end() - 1)) > 1 and NUMBER.fullmatch(args[1]):
            found[m.start()] = m[0] + ', '.join(args)
    own = definitions(code, shared_helpers() | helpers(code, shared_helpers()))
    adders = shared_helpers() | {name: which for _, name, which in own}
    for m in CALL.finditer(code):
        if m[1] in adders and m[1] not in ('R', 'W', 'Rd', 'Wr', 'Read', 'Write'):
            args = arguments(code, m.end() - 1)
            before = [which for place, name, which in own if name == m[1] and place <= m.start()]  # a name can be used again for something else
            for place in (i for i in (before[-1] if before else adders[m[1]]) if i < len(args) and is_number(args[i]) and (args[i] != '0' or len(args) == 1)):
                found[m.start() + place] = m[0] + ', '.join(args) + ')'
    for name in makers(code):
        for m in re.finditer(rf'\b{name}\((.[^()]*)\)', code):
            if any(is_number(t) and t != '0' for _, t in terms(m[1])):
                found[m.start()] = m[0]
    for place, what, size in lone_sizes(code):
        size = re.sub(r'^(?:u32|u64)\{(.*)\}$', r'\1', size)
        if NUMBER.fullmatch(size) and number(size) > 8 and number(size) not in VECTORS:
            found[place] = ' '.join(what.split())
    through = readers(code) | {'IsHeapPointer': {0}}
    for m in CALL.finditer(code):
        if m[1] in through or m[1] in ('CallA', 'CallV', 'VcallVoid'):
            start = m.end()
            for i, a in enumerate(arguments(code, m.end() - 1)):
                start = code.find(a, start)
                parts = [t for _, t in terms(a)]
                numbers = [t for t in parts if NUMBER.fullmatch(t) and t not in ('0', '1')]
                if i not in through.get(m[1], range(1, 99)) or not any(REGISTER.fullmatch(t) or NAME.fullmatch(t) and not SIZE.fullmatch(t) for t in parts):
                    continue
                if numbers and not steps_on(a, numbers[-1]) and not any(start <= place < start + len(a) for place in found):
                    found[start] = a
    for m in LIST_CALL.finditer(code):
        if re.search(rf'\bauto {m[1]} = \[[^\]]*\]\(std::initializer_list<u32> (?:starts|offsets)\)', code):
            found |= {m.start(2) + n.start(): f'{m[1]}({n[0]})' for n in NUMBER.finditer(m[2])}
    return sorted(found.items())


def count(text):
    return len(places(text))


def files(port=PORT):
    """[(name from port/, path)]: the renderer without the binding folder, and the folders beside it that boundaries.py watches too"""
    port = Path(port)
    beside = [(p.relative_to(port).as_posix(), p) for folder in ('ui', 'app', 'tools/replay') for p in sorted((port / folder).rglob('*'))]
    return [(name, p) for name, p in (*cppscan.renderer_files(port), *beside)
            if p.suffix in ('.cpp', '.h', '.inl', '.inc') and not name.startswith(('arico/binding/', 'tools/shader-build/'))]


def scan(port=PORT):
    counts = {name: count(cppscan.read(p)) for name, p in files(port)}
    return {name: n for name, n in counts.items() if n}


def allowed(text=None):
    text = ALLOWED.read_text(encoding='utf-8') if text is None else text
    rows = (line.split('\t') for line in text.splitlines() if line and not line.startswith('#'))
    return {name: int(n) for name, n in rows}


def too_many(now, limits):
    return {name: (n, limits.get(name, 0)) for name, n in now.items() if n > limits.get(name, 0)}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--lower', action='store_true', help='write the numbers that went down')
    ap.add_argument('--list', metavar='PART', nargs='?', const='', help='show every place, or those in files with PART in their name')
    ap.add_argument('--since', metavar='COMMIT', help='also refuse what was added to the list, or raised in it, since that commit')
    a = ap.parse_args()
    if a.list is not None:
        for name, p in files():
            text = cppscan.read(p) if a.list in name else ''
            for place, code in places(text):
                print(f'{name}:{text.count(chr(10), 0, place) + 1}: {code}')
        return 0
    now, limits = scan(), allowed()
    if a.lower:
        limits = {name: min(n, now[name]) for name, n in limits.items() if name in now}
        ALLOWED.write_text(HEADER + ''.join(f'{f}\t{n}\n' for f, n in sorted(limits.items())), encoding='utf-8', newline='\n')
    wrong = too_many(now, limits)
    for name, (n, limit) in wrong.items():
        print(f'{name}: {n} raw offsets, allowed {limit}: name the field (docs/agents/hooking-a-game-function.md)')
    print(f'{sum(now.values())} raw offsets in {len(now)} files, allowed {sum(limits.values())}')
    raised = cppscan.raised(ALLOWED, a.since, allowed) if a.since else {}
    for name, (n, before) in sorted(raised.items()):
        print(f'{name}: raw_offsets.txt allows {n}, before this change {before}: the list only goes down, name the fields')
    return bool(wrong or raised)


if __name__ == '__main__':
    sys.exit(main())
