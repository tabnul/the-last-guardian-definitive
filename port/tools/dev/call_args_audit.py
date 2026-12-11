"""Audit: hand-written calls into game code vs the argument registers the game function reads.

Covers CallA(addr, ...), CallG(addr, ...) and reinterpret_cast<R(PS4_SYSV_ABI*)(...)>(Global(addr))(...).
For each target it disassembles the start of the game function from your own eboot.bin (straight line,
from the entry to the first call/jmp/ret) and lists the integer argument registers read before written.
A call that passes fewer integer arguments than that is printed as SHORT.

Not covered: Virtual(obj, slot) calls, calls through a variable, xmm (float) and stack arguments,
reads that only happen after the first call or in a later branch. Varargs functions (log, sprintf)
always show as SHORT; they are not real.

Usage: python -I call_args_audit.py <gpu/native dir> <CUSA03745 eboot.bin> <out.json>
Needs llvm-mc on PATH (or LLVM_MC=<path>).
"""
import os, re, sys, subprocess, json

MC = os.environ.get('LLVM_MC', 'llvm-mc')
CODE_OFFSET = 0xbe90  # file offset of guest address 0 in the CUSA03745 eboot.bin (code segment is stored uncompressed)
INT_REGS = ['rdi', 'rsi', 'rdx', 'rcx', 'r8', 'r9']
ALIAS = {}
for full, subs in {
    'rdi': ['edi', 'di', 'dil'], 'rsi': ['esi', 'si', 'sil'], 'rdx': ['edx', 'dx', 'dl', 'dh'],
    'rcx': ['ecx', 'cx', 'cl', 'ch'], 'r8': ['r8d', 'r8w', 'r8b'], 'r9': ['r9d', 'r9w', 'r9b']}.items():
    ALIAS[full] = full
    for s in subs:
        ALIAS[s] = full
WRITE_ONLY = {'mov', 'movabs', 'lea', 'movzx', 'movsx', 'movsxd', 'pop', 'movq', 'movd'}
STOP = {'ret', 'jmp', 'call', 'ud2', 'hlt'}

src, EBOOT, out = sys.argv[1], sys.argv[2], sys.argv[3]
files = []
for root, _, fs in os.walk(src):
    for f in fs:
        if f.endswith(('.cpp', '.h')):
            files.append(os.path.join(root, f))

const_re = re.compile(r'\b([A-Za-z_]\w*)\s*=\s*(0x0[0-9a-fA-F]{7})\b')
consts_global, consts_file = {}, {}
for p in files:
    t = open(p, encoding='utf-8', errors='replace').read()
    d = {n: int(v, 16) for n, v in const_re.findall(t)}
    consts_file[p] = d
    if p.endswith('.h'):
        consts_global.update(d)

def split_args(s, i):
    """s[i] is just after '('; return (args list, end index)."""
    depth, cur, args = 0, '', []
    while i < len(s):
        c = s[i]
        if c in '([{':
            depth += 1
        elif c in ')]}':
            if depth == 0:
                args.append(cur.strip())
                return args, i
            depth -= 1
        elif c == '<' and re.match(r'[A-Za-z_]', s[i + 1:i + 2] or ''):
            pass
        if c == ',' and depth == 0:
            args.append(cur.strip()); cur = ''
        else:
            cur += c
        i += 1
    return args, i

call_re = re.compile(r'\b(CallA|CallG)\s*\(')
calls = []
for p in files:
    t = open(p, encoding='utf-8', errors='replace').read()
    for m in call_re.finditer(t):
        line = t.count('\n', 0, m.start()) + 1
        pre = t[max(0, m.start() - 40):m.start()]
        if re.search(r'u64\s*$', pre):  # the definition itself
            continue
        args, _ = split_args(t, m.end())
        if not args or args[0] in ('ghidra',):
            continue
        tgt = args[0].split('::')[-1]
        addr = None
        if re.fullmatch(r'0x[0-9a-fA-F]+', tgt):
            addr = int(tgt, 16)
        else:
            addr = consts_file[p].get(tgt, consts_global.get(tgt))
        calls.append(dict(file=os.path.relpath(p, src).replace('\\', '/'), line=line, target=args[0], addr=addr,
                          nargs=len(args) - 1, args=args[1:]))

cast_re = re.compile(r'reinterpret_cast<[^<>]*?\(\s*PS4_SYSV_ABI\s*\*\s*\)\s*\(([^()]*)\)\s*>\s*\(\s*Global\(\s*([\w:]+)\s*\)\s*\)')
for p in files:
    t = open(p, encoding='utf-8', errors='replace').read()
    for m in cast_re.finditer(t):
        types = [x for x in m.group(1).split(',') if x.strip() and x.strip() != 'void']
        tgt = m.group(2).split('::')[-1]
        addr = int(tgt, 16) if re.fullmatch(r'0x[0-9a-fA-F]+', tgt) else consts_file[p].get(tgt, consts_global.get(tgt))
        nint = sum(1 for x in types if not re.search(r'float|double', x))
        calls.append(dict(file=os.path.relpath(p, src).replace('\\', '/'), line=t.count('\n', 0, m.start()) + 1,
                          target=m.group(2), addr=addr, nargs=nint, args=types, style='cast'))
eb = open(EBOOT, 'rb')
cache = {}

def disasm(ghidra, n=512):
    v = ghidra - 0x1000000
    eb.seek(CODE_OFFSET + v)
    b = eb.read(n)
    r = subprocess.run([MC, '--disassemble', '-triple=x86_64', '-output-asm-variant=1'],
                       input=' '.join('0x%02x' % x for x in b), capture_output=True, text=True)
    ins = []
    for l in r.stdout.splitlines():
        l = l.strip()
        if not l or l.startswith('.') or l.startswith('#'):
            continue
        ins.append(l.split('#')[0].strip())
    return ins

reg_tok = re.compile(r'\b(r[a-z0-9]+|e[a-z]{2}|[a-d][lhx]|[sd]il?|[sd]i)\b')

def reads(ghidra, depth=0):
    """Integer argument registers read before written, straight-line from entry; follows a leading jmp (tail call)."""
    key = ghidra
    if key in cache:
        return cache[key]
    ins = disasm(ghidra)
    written, read = set(), set(); firsts = []
    note = ''
    for k, l in enumerate(ins[:200]):
        parts = l.split(None, 1)
        op = parts[0]
        ops = parts[1] if len(parts) > 1 else ''
        if op in ('lock', 'rep', 'repne') and ops:
            parts = ops.split(None, 1); op = parts[0]; ops = parts[1] if len(parts) > 1 else ''
        operands = [o.strip() for o in re.split(r',(?![^\[]*\])', ops)] if ops else []
        def regs_in(s):
            return {ALIAS[x] for x in reg_tok.findall(s) if x in ALIAS}
        if op == 'xor' and len(operands) == 2 and operands[0] == operands[1]:
            for r in regs_in(operands[0]):
                written.add(r)
            continue
        if op in ('rdtsc','rdtscp','cpuid'):
            written |= {'rdx','rcx'}; continue
        srcs, dsts = set(), set()
        for j, o in enumerate(operands):
            rs = regs_in(o)
            if '[' in o or j > 0:
                srcs |= rs
            else:
                dsts |= rs
                if op not in WRITE_ONLY and not op.startswith('set'):
                    srcs |= rs
        if op == 'push':
            srcs |= dsts
        for r in srcs:
            if r not in written and r not in read:
                read.add(r); firsts.append(f'{r}@{k}:{l}')
        for r in dsts:
            if not (op.startswith('cmp') or op.startswith('test') or op == 'push'):
                written.add(r)
        if op in STOP or op.startswith('j') and op != 'jmp' and False:
            if op == 'jmp' and depth < 2 and k < 3 and re.fullmatch(r'0x[0-9a-f]+|[-+]?\d+', operands[0] if operands else ''):
                note = 'tailjmp'
            if op == 'call':
                note = note or f'stop@call#{k}'
            break
    nint = 0
    for i, r in enumerate(INT_REGS):
        if r in read:
            nint = i + 1
    cache[key] = (nint, sorted(read, key=INT_REGS.index), note, firsts)
    return cache[key]

rows = []
for c in calls:
    if c['addr'] is None:
        c['status'] = 'unresolved'
        rows.append(c); continue
    n, rd, note, head = reads(c['addr'])
    c['reads'] = rd; c['need'] = n; c['note'] = note; c['head'] = head
    c['status'] = 'SHORT' if c['nargs'] < n else 'ok'
    rows.append(c)

json.dump(rows, open(out, 'w'), indent=1, default=str)
short = [r for r in rows if r['status'] == 'SHORT']
unres = [r for r in rows if r['status'] == 'unresolved']
print(f"calls {len(rows)}  unique targets {len(cache)}  SHORT {len(short)}  unresolved {len(unres)}")
for r in short:
    print(f"{r['file']}:{r['line']}  {r['target']}=0x{r['addr']:08x} passes {r['nargs']} reads {r['reads']} {r['note']}")
